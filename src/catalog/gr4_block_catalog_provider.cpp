#include "block_catalog_json.hpp"
#include "../runtime/settings_json.hpp"
#include "gr4cp/catalog/gr4_block_catalog_provider.hpp"
#include "gr4cp/catalog/gr4_block_catalog_provider_detail.hpp"
#include "gr4cp/runtime/plugin_loader.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/wait.h>
#include <unistd.h>
#endif

// Only explicit instance observation uses a worker.
#if !defined(__EMSCRIPTEN__) && !defined(_WIN32)
#define GR4CP_REFLECT_IN_WORKER 1
#else
#define GR4CP_REFLECT_IN_WORKER 0
#endif

#include <gnuradio-4.0/BlockModel.hpp>
#include <gnuradio-4.0/PluginLoader.hpp>
#include <gnuradio-4.0/Settings.hpp>
#include <nlohmann/json.hpp>

namespace gr4cp::catalog {

namespace {

std::string to_title_case(std::string value) {
    bool capitalize = true;
    for (char& ch : value) {
        if (ch == '_' || ch == '-' || ch == '.') {
            ch = ' ';
            capitalize = true;
            continue;
        }
        ch = static_cast<char>(capitalize ? std::toupper(static_cast<unsigned char>(ch))
                                          : std::tolower(static_cast<unsigned char>(ch)));
        capitalize = std::isspace(static_cast<unsigned char>(ch)) != 0;
    }
    return value;
}

std::string derive_name_from_id(const std::string& id) {
    const auto separator = id.find_last_of("./:", id.find('<'));
    const auto raw_name = separator == std::string::npos ? id : id.substr(separator + 1);
    return to_title_case(raw_name);
}

std::optional<std::string> value_as_string(const gr::pmt::Value& value) {
    std::optional<std::string> result;
    gr::pmt::ValueVisitor([&result](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::same_as<T, std::pmr::string> || std::same_as<T, std::string>) {
            result = std::string(item);
        } else if constexpr (std::same_as<T, std::string_view>) {
            result = std::string(item);
        }
    }).visit(value);
    return result;
}

std::optional<std::vector<std::string>> value_as_string_list(
    const gr::pmt::Value& value, std::optional<std::string_view> non_string = std::nullopt) {
    std::optional<std::vector<std::string>> result;
    gr::pmt::ValueVisitor([&result, non_string](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::same_as<T, gr::Tensor<std::pmr::string>>) {
            std::vector<std::string> values;
            values.reserve(item.size());
            for (const auto& entry : item) {
                values.emplace_back(entry);
            }
            result = std::move(values);
        } else if constexpr (std::same_as<T, gr::Tensor<gr::pmt::Value>>) {
            std::vector<std::string> values;
            values.reserve(item.size());
            for (const auto& entry : item) {
                const auto string_value = value_as_string(entry);
                if (string_value) {
                    values.push_back(*string_value);
                } else if (non_string) {
                    values.emplace_back(*non_string);
                } else {
                    return;
                }
            }
            result = std::move(values);
        } else if constexpr (std::same_as<T, std::string_view>) {
            result = std::vector<std::string>{std::string(item)};
        }
    }).visit(value);
    return result;
}

std::string block_name(const gr::BlockModel& block, const std::string& id) {
    const std::string reflected_name(block.name());
    if (!reflected_name.empty() && reflected_name != id && reflected_name.find("::") == std::string::npos) {
        return reflected_name;
    }
    return derive_name_from_id(id);
}

std::optional<std::string> parameter_meta_string(const gr::property_map& meta,
                                                 std::string_view parameter_name,
                                                 std::string_view suffix) {
    const auto it = meta.find(std::string(parameter_name) + std::string(suffix));
    if (it == meta.end()) {
        return std::nullopt;
    }
    return value_as_string(it->second);
}

std::optional<std::vector<std::string>> parameter_meta_string_list(const gr::property_map& meta,
                                                                   std::string_view parameter_name,
                                                                   std::string_view suffix) {
    const auto it = meta.find(std::string(parameter_name) + std::string(suffix));
    if (it == meta.end()) {
        return std::nullopt;
    }
    return value_as_string_list(it->second);
}

std::string parameter_type_name(const gr::pmt::Value& value) {
    using ValueType = gr::pmt::Value::ValueType;

    if (value.is_map()) {
        return "map";
    }
    if (value.is_complex()) {
        return "complex";
    }
    if (value.is_tensor()) {
        switch (value.value_type()) {
        case ValueType::Bool: return "bool_vector";
        case ValueType::Int8:
        case ValueType::Int16:
        case ValueType::Int32:
        case ValueType::Int64:
        case ValueType::UInt8:
        case ValueType::UInt16:
        case ValueType::UInt32:
        case ValueType::UInt64: return "int_vector";
        case ValueType::Float32: return "float32_vector";
        case ValueType::Float64: return "float64_vector";
        case ValueType::ComplexFloat32: return "complex_float32_vector";
        case ValueType::ComplexFloat64: return "complex_float64_vector";
        case ValueType::String: return "string_vector";
        case ValueType::Value: return "value_vector";
        case ValueType::Monostate: return "vector";
        }
    }
    if (value.is_string()) {
        return "string";
    }
    if (value.value_type() == gr::pmt::Value::ValueType::Bool) {
        return "bool";
    }
    if (value.is_integral()) {
        return "int";
    }
    if (value.is_floating_point()) {
        return "float";
    }
    return "value";
}

std::optional<std::string> parameter_value_kind(const gr::pmt::Value& value) {
    if (!value.is_map() && !value.is_tensor()) {
        return std::string("scalar");
    }
    return std::nullopt;
}

std::optional<std::vector<std::string>> parameter_enum_choices(const gr::property_map& meta, std::string_view name) {
    return parameter_meta_string_list(meta, name, "::enum_values");
}

std::optional<std::string> parameter_enum_type(const gr::property_map& meta, std::string_view name) {
    return parameter_meta_string(meta, name, "::enum_type");
}

std::optional<std::string> parameter_runtime_mutability(std::string_view name) {
    if (name == "name" || name == "unique_name") {
        return std::string("immutable");
    }
    return std::nullopt;
}

#if GR4CP_REFLECT_IN_WORKER

std::optional<domain::BlockPortCardinalityKind> cardinality_kind_from_string(std::string_view value) {
    if (value == "fixed") {
        return domain::BlockPortCardinalityKind::Fixed;
    }
    if (value == "dynamic") {
        return domain::BlockPortCardinalityKind::Dynamic;
    }
    return std::nullopt;
}

#endif  // GR4CP_REFLECT_IN_WORKER

std::optional<int> port_count_lower_bound(std::string_view parameter_name) {
    if (parameter_name == "n_inputs" || parameter_name == "n_outputs" || parameter_name == "n_ports") {
        return 1;
    }
    return std::nullopt;
}

std::optional<int> port_count_upper_bound(std::string_view parameter_name) {
    if (parameter_name == "n_inputs" || parameter_name == "n_outputs" || parameter_name == "n_ports") {
        return 32;
    }
    return std::nullopt;
}

std::optional<std::string> infer_collection_size_parameter(std::string_view collection_name,
                                                           bool is_input,
                                                           const std::vector<domain::BlockParameterDescriptor>& parameters) {
    std::vector<std::string> candidates;
    const auto add_candidate = [&](std::string value) {
        candidates.push_back(std::move(value));
    };

    auto add_patterns = [&](std::string_view alias) {
        add_candidate("n_" + std::string(alias));
        add_candidate("num_" + std::string(alias));
        add_candidate(std::string(alias));
        add_candidate(std::string(alias) + "_count");
        add_candidate("count_" + std::string(alias));
    };

    const std::string base(collection_name);
    const auto singular = [&base]() {
        if (base.size() > 3 && base.ends_with("ies")) {
            return base.substr(0, base.size() - 3) + "y";
        }
        if (base.size() > 1 && base.ends_with('s')) {
            return base.substr(0, base.size() - 1);
        }
        return base;
    }();
    const auto plural = [&base]() {
        if (base.ends_with('s')) {
            return base;
        }
        if (base.ends_with('y') && base.size() > 1) {
            return base.substr(0, base.size() - 1) + "ies";
        }
        return base + "s";
    }();

    add_patterns(base);
    if (singular != base) {
        add_patterns(singular);
    }
    if (plural != base && plural != singular) {
        add_patterns(plural);
    }
    add_patterns(is_input ? "in" : "out");
    add_patterns(is_input ? "input" : "output");
    add_patterns(is_input ? "inputs" : "outputs");

    std::vector<std::string> unique_candidates;
    std::set<std::string> seen;
    unique_candidates.reserve(candidates.size());
    for (const auto& candidate : candidates) {
        if (seen.insert(candidate).second) {
            unique_candidates.push_back(candidate);
        }
    }

    const auto matches = [&](const std::string& candidate) {
        return std::find_if(parameters.begin(), parameters.end(), [&](const auto& parameter) {
                   return parameter.name == candidate;
               }) != parameters.end();
    };

    for (const auto& candidate : unique_candidates) {
        if (matches(candidate)) {
            return candidate;
        }
    }

    return std::nullopt;
}

std::string trim_copy(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\n\r");
    if (first == std::string_view::npos) {
        return "";
    }
    const auto last = value.find_last_not_of(" \t\n\r");
    return std::string(value.substr(first, last - first + 1));
}

std::optional<std::string> infer_collection_element_type(std::string_view block_id) {
    const auto open = block_id.find('<');
    const auto close = block_id.rfind('>');
    if (open == std::string_view::npos || close == std::string_view::npos || close <= open + 1) {
        return std::nullopt;
    }

    std::string_view args = block_id.substr(open + 1, close - open - 1);
    std::size_t depth = 0;
    for (std::size_t index = 0; index < args.size(); ++index) {
        const char ch = args[index];
        if (ch == '<') {
            ++depth;
        } else if (ch == '>') {
            if (depth > 0) {
                --depth;
            }
        } else if (ch == ',' && depth == 0) {
            args = args.substr(0, index);
            break;
        }
    }

    const auto type = trim_copy(args);
    if (type.empty()) {
        return std::nullopt;
    }
    return type;
}

struct CollectionMetadata {
    domain::BlockPortCardinalityKind cardinality_kind{domain::BlockPortCardinalityKind::Fixed};
    std::optional<int> current_port_count;
    std::optional<int> min_port_count;
    std::optional<int> max_port_count;
    std::optional<std::string> size_parameter;
    std::optional<std::string> element_type;
};

CollectionMetadata infer_collection_metadata(std::string_view collection_name,
                                             std::string_view block_id,
                                             bool is_input,
                                             const std::vector<domain::BlockParameterDescriptor>& parameters,
                                             std::size_t current_count) {
    CollectionMetadata metadata;
    metadata.cardinality_kind = domain::BlockPortCardinalityKind::Dynamic;
    metadata.current_port_count = static_cast<int>(current_count);
    metadata.min_port_count = current_count == 0 ? 0 : 1;
    metadata.max_port_count = -1;
    metadata.size_parameter = infer_collection_size_parameter(collection_name, is_input, parameters);
    metadata.element_type = infer_collection_element_type(block_id);

    if (metadata.size_parameter.has_value()) {
        if (const auto lower = port_count_lower_bound(*metadata.size_parameter)) {
            metadata.min_port_count = *lower;
        }
        if (const auto upper = port_count_upper_bound(*metadata.size_parameter)) {
            metadata.max_port_count = *upper;
        }
    }

    return metadata;
}

domain::BlockPortDescriptor to_port_descriptor(const gr::BlockModel::DynamicPortOrCollection& port_or_collection,
                                               std::string_view block_id,
                                               const std::vector<domain::BlockParameterDescriptor>& parameters,
                                               bool is_input) {
    return std::visit(
        [&](const auto& item) -> domain::BlockPortDescriptor {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::same_as<T, gr::DynamicPort>) {
                domain::BlockPortDescriptor descriptor;
                descriptor.name = std::string(item.metaInfo.name);
                descriptor.type = item.typeName();
                descriptor.cardinality_kind = domain::BlockPortCardinalityKind::Fixed;
                descriptor.current_port_count = 1;
                descriptor.min_port_count = 1;
                descriptor.max_port_count = 1;
                return descriptor;
            } else {
                std::string type = item.ports.empty() ? std::string() : std::string(item.ports.front().typeName());
                const auto metadata = infer_collection_metadata(item.name, block_id, is_input, parameters, item.ports.size());
                if (type.empty() && metadata.element_type.has_value()) {
                    type = *metadata.element_type;
                }
                domain::BlockPortDescriptor descriptor;
                descriptor.name = std::string(item.name);
                descriptor.type = std::move(type);
                descriptor.cardinality_kind = metadata.cardinality_kind;
                descriptor.current_port_count = metadata.current_port_count;
                descriptor.min_port_count = metadata.min_port_count;
                descriptor.max_port_count = metadata.max_port_count;
                descriptor.size_parameter = metadata.size_parameter;
                return descriptor;
            }
        },
        port_or_collection);
}

std::vector<domain::BlockPortDescriptor> to_ports(gr::BlockModel::DynamicPorts& ports,
                                                  std::string_view block_id,
                                                  const std::vector<domain::BlockParameterDescriptor>& parameters,
                                                  bool is_input) {
    std::vector<domain::BlockPortDescriptor> descriptors;
    descriptors.reserve(ports.size());
    for (const auto& port : ports) {
        descriptors.push_back(to_port_descriptor(port, block_id, parameters, is_input));
    }
    return descriptors;
}

domain::BlockParameterDefault parameter_default_value(const gr::pmt::Value& value) {
    domain::BlockParameterDefault result = nullptr;
    gr::pmt::ValueVisitor([&result](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::same_as<T, bool>) {
            result = item;
        } else if constexpr (std::integral<T> && !std::same_as<T, bool>) {
            if constexpr (std::signed_integral<T>) {
                if (item >= std::numeric_limits<int>::min() && item <= std::numeric_limits<int>::max()) {
                    result = static_cast<int>(item);
                }
            } else if (item <= static_cast<T>(std::numeric_limits<int>::max())) {
                result = static_cast<int>(item);
            }
        } else if constexpr (std::floating_point<T>) {
            result = static_cast<double>(item);
        } else if constexpr (std::same_as<T, std::pmr::string> || std::same_as<T, std::string>) {
            result = std::string(item);
        } else if constexpr (std::same_as<T, std::string_view>) {
            result = std::string(item);
        }
    }).visit(value);
    return result;
}

std::string parameter_summary(const gr::property_map& meta, std::string_view name) {
    if (const auto description = parameter_meta_string(meta, name, "::description");
        description.has_value() && !description->empty()) {
        return *description;
    }
    if (const auto documentation = parameter_meta_string(meta, name, "::documentation");
        documentation.has_value() && !documentation->empty()) {
        return *documentation;
    }
    return "";
}

// Declaration types are available even when a default value cannot be observed.
std::string normalized_type(std::string_view declared) {
    const auto type = declared.substr(0, declared.find('['));
    const bool vector = type.ends_with("_vector");
    if (type.starts_with("int") || type.starts_with("uint")) return vector ? "int_vector" : "int";
    if (type.starts_with("float") && !vector) return "float";
    if (type.starts_with("str")) return vector ? "string_vector" : "string";
    if (type.starts_with("complex")) {
        if (!vector) return "complex";
        return type == "complex32_vector" ? "complex_float32_vector" : "complex_float64_vector";
    }
    return type.empty() ? "value" : std::string(type);
}

std::vector<domain::BlockParameterDescriptor> to_parameters(const gr::property_map& declarations,
                                                            const gr::property_map& defaults = {},
                                                            const std::set<std::string>* writable = nullptr) {
    std::set<std::string> names;
    for (const auto& [key, _] : declarations) {
        const std::string_view name(key);
        if (name.ends_with("::type")) names.emplace(name.substr(0, name.size() - 6));
    }
    for (const auto& [key, _] : defaults) names.emplace(key);

    std::vector<domain::BlockParameterDescriptor> descriptors;
    for (const auto& name : names) {
        const auto& values = writable ? defaults : declarations;
        const auto value = values.find(writable ? name : name + "::default");
        const auto declared = parameter_meta_string(declarations, name, "::type");
        const bool available = value != values.end();
        const auto marker = declarations.find(name + "::runtime_default");
        const bool runtime_default = marker != declarations.end() && marker->second.value_or(false);
        domain::BlockParameterDescriptor descriptor(
            name,
            available ? parameter_type_name(value->second) : normalized_type(declared.value_or("")),
            false,
            available && !runtime_default ? parameter_default_value(value->second) : domain::BlockParameterDefault(nullptr),
            parameter_summary(declarations, name));
        descriptor.runtime_default = runtime_default;
        descriptor.runtime_mutability = parameter_runtime_mutability(name);
        if (!descriptor.runtime_mutability && (parameter_meta_string(declarations, name, "::access") == "read_only" ||
                                                (writable && !writable->contains(name)))) {
            descriptor.runtime_mutability = "read_only";
        }
        if (available) descriptor.value_kind = parameter_value_kind(value->second);
        descriptor.enum_choices = parameter_enum_choices(declarations, name);
        descriptor.enum_type = parameter_enum_type(declarations, name);
        descriptors.push_back(std::move(descriptor));
    }
    return descriptors;
}

gr::RegisteredTypeDescription registered_type(gr::PluginLoader& loader, const std::string& id) {
    auto type = loader.describeBlock(id);
    if (!type || !type->declarations) throw CatalogLoadError("no declarations for registered block: " + id);
    return std::move(*type);
}

template<typename T>
const T* schema_field(const gr::property_map& map, std::string_view key) {
    const auto it = map.find(key);
    return it == map.end() ? nullptr : it->second.get_if<T>();
}

// Only the producer knows the element type of an empty collection. Never
// construct the block or infer a type from the spelling of its registry key.
std::vector<domain::BlockPortDescriptor> declared_ports(const gr::property_map& schema, std::string_view direction) {
    const auto* entries = schema_field<gr::property_map>(schema, direction);
    if (!entries) throw CatalogLoadError("missing port schema direction: " + std::string(direction));

    std::vector<domain::BlockPortDescriptor> ports(entries->size());
    for (const auto& [name, value] : *entries) {
        const auto* entry = value.get_if<gr::property_map>();
        const auto* index = entry ? schema_field<std::uint64_t>(*entry, "index") : nullptr;
        if (!index || *index >= ports.size() || !ports[*index].type.empty()) {
            throw CatalogLoadError("invalid port schema index for " + std::string(name));
        }
        auto& port = ports[*index];
        port.name = name;
        port.type = parameter_meta_string(*entry, "", "type").value_or("");
        const auto shape = parameter_meta_string(*entry, "", "collection_kind");
        if (port.type.empty() || (shape != "single" && shape != "fixed" && shape != "dynamic")) {
            throw CatalogLoadError("invalid port schema for " + port.name);
        }
        if (shape == "single") {
            port.min_port_count = port.max_port_count = 1;
        } else if (shape == "fixed") {
            const auto* extent = schema_field<std::uint64_t>(*entry, "fixed_extent");
            if (!extent || !std::in_range<int>(*extent)) {
                throw CatalogLoadError("invalid fixed extent for " + port.name);
            }
            port.fixed_extent = static_cast<int>(*extent);
            port.min_port_count = port.max_port_count = port.fixed_extent;
        } else {
            port.cardinality_kind = domain::BlockPortCardinalityKind::Dynamic;
        }
    }
    return ports;
}

domain::BlockDescriptor describe_registered_block(const gr::RegisteredTypeDescription& type, const std::string& id) {
    const auto& declarations = *type.declarations;
    domain::BlockDescriptor descriptor{
        .id = id,
        .canonical_type = type.canonicalName,
        .name = derive_name_from_id(id),
        .category = detail::derive_category_from_block_id(id),
        .summary = parameter_meta_string(declarations, "", "description").value_or(""),
        .inputs = {},
        .outputs = {},
        .parameters = to_parameters(declarations),
    };
    const auto* schema = schema_field<gr::property_map>(declarations, "gr:port_schema");
    if (!schema) return descriptor;  // Graphs and ambiguous overrides have no declared port list.
    const auto* version = schema_field<std::uint32_t>(*schema, "version");
    if (!version || *version != 1) throw CatalogLoadError("unsupported port schema for " + id);
    descriptor.inputs = declared_ports(*schema, "inputs");
    descriptor.outputs = declared_ports(*schema, "outputs");
    constexpr std::string_view suffix = "::port_count_for";
    for (const auto& [key, value] : declarations) {
        if (!std::string_view(key).ends_with(suffix)) continue;
        const auto single = value_as_string(value);
        const auto targets = single ? std::vector<std::string>{*single} : value_as_string_list(value);
        if (!targets) continue;
        for (auto* direction : {&descriptor.inputs, &descriptor.outputs}) {
            for (auto& port : *direction) {
                if (port.cardinality_kind == domain::BlockPortCardinalityKind::Dynamic &&
                    std::ranges::contains(*targets, port.name)) {
                    port.size_parameter = std::string(key.data(), key.size() - suffix.size());
                }
            }
        }
    }
    return descriptor;
}

// The declaration owns the type and shape, even when a collection has no
// members to inspect. Match each direction independently and keep schema order.
void observe_ports(std::vector<domain::BlockPortDescriptor>& declared,
                   gr::BlockModel::DynamicPorts& ports,
                   std::string_view id,
                   const std::vector<domain::BlockParameterDescriptor>& parameters,
                   bool is_input) {
    if (declared.empty()) {
        declared = to_ports(ports, id, parameters, is_input);
        return;
    }

    for (const auto& port : ports) {
        const auto* collection = std::get_if<gr::BlockModel::NamedPortCollection>(&port);
        const std::string_view name = collection ? collection->name : std::string_view(std::get<gr::DynamicPort>(port).metaInfo.name);
        const auto it = std::ranges::find(declared, name, &domain::BlockPortDescriptor::name);
        if (it == declared.end()) continue;

        it->current_port_count = collection ? static_cast<int>(collection->ports.size()) : 1;
        if (it->size_parameter) {
            it->min_port_count = port_count_lower_bound(*it->size_parameter);
            it->max_port_count = port_count_upper_bound(*it->size_parameter);
        }
    }
}

// Deliberate default-instance enrichment; no lifecycle initialization or start.
domain::BlockDescriptor reflect_block(gr::PluginLoader& loader, const std::string& id) {
    const auto type = registered_type(loader, id);
    auto descriptor = describe_registered_block(type, id);
    auto instantiated = loader.instantiateOrError(id);
    if (!instantiated || !*instantiated) {
        throw CatalogLoadError("failed to instantiate GNU Radio 4 block for catalog: " + id);
    }
    const auto& block = *instantiated;
    (void)block->check({});
    const auto& declarations = *type.declarations;
    const auto writable = block->writableMembers();
    descriptor.name = block_name(*block, id);
    descriptor.parameters = to_parameters(declarations, gr::settings::heldValues(block->get()), &writable);
    observe_ports(descriptor.inputs, block->dynamicInputPorts(), id, descriptor.parameters, true);
    observe_ports(descriptor.outputs, block->dynamicOutputPorts(), id, descriptor.parameters, false);
    return descriptor;
}

// The reflection worker hands its result back through a pipe as JSON
#if GR4CP_REFLECT_IN_WORKER

domain::BlockPortDescriptor parse_port_descriptor(const nlohmann::json& value) {
    domain::BlockPortDescriptor port;
    port.name = value.at("name").get<std::string>();
    port.type = value.at("type").get<std::string>();
    if (const auto it = value.find("cardinality_kind"); it != value.end() && it->is_string()) {
        if (const auto parsed = cardinality_kind_from_string(it->get<std::string>()); parsed.has_value()) {
            port.cardinality_kind = *parsed;
        }
    }
    const auto read = [&]<typename T>(const char* key, std::optional<T>& field) {
        if (const auto it = value.find(key); it != value.end()) {
            field = it->get<T>();
        }
    };
    read("fixed_extent", port.fixed_extent);
    read("current_port_count", port.current_port_count);
    read("min_port_count", port.min_port_count);
    read("max_port_count", port.max_port_count);
    read("size_parameter", port.size_parameter);
    return port;
}

domain::BlockParameterDescriptor parse_parameter_descriptor(const nlohmann::json& value) {
    domain::BlockParameterDescriptor parameter(
        value.at("name").get<std::string>(),
        value.at("type").get<std::string>(),
        value.at("required").get<bool>(),
        value.at("default"),
        value.at("summary").get<std::string>());
    const auto read = [&]<typename T>(const char* key, std::optional<T>& field) {
        if (const auto it = value.find(key); it != value.end()) {
            field = it->get<T>();
        }
    };
    read("runtime_mutability", parameter.runtime_mutability);
    parameter.runtime_default = value.value("runtime_default", false);
    read("value_kind", parameter.value_kind);
    read("enum_choices", parameter.enum_choices);
    read("enum_type", parameter.enum_type);
    return parameter;
}

domain::BlockDescriptor parse_block_descriptor(const std::string& payload) {
    const auto value = nlohmann::json::parse(payload);
    domain::BlockDescriptor block;
    block.id = value.at("id").get<std::string>();
    if (const auto it = value.find("canonical_type"); it != value.end() && it->is_string()) {
        const auto canonical_type = it->get<std::string>();
        if (!canonical_type.empty()) {
            block.canonical_type = canonical_type;
        }
    }
    block.name = value.at("name").get<std::string>();
    block.category = value.at("category").get<std::string>();
    block.summary = value.at("summary").get<std::string>();

    for (const auto& input : value.at("inputs")) {
        block.inputs.push_back(parse_port_descriptor(input));
    }
    for (const auto& output : value.at("outputs")) {
        block.outputs.push_back(parse_port_descriptor(output));
    }
    for (const auto& parameter : value.at("parameters")) {
        block.parameters.push_back(parse_parameter_descriptor(parameter));
    }
    return block;
}

void write_all(int fd, std::string_view data) {
    std::size_t written = 0;
    while (written < data.size()) {
        const auto result = ::write(fd, data.data() + written, data.size() - written);
        if (result <= 0) {
            break;
        }
        written += static_cast<std::size_t>(result);
    }
}

domain::BlockDescriptor reflect_block_in_subprocess(gr::PluginLoader& loader, const std::string& id) {
    std::array<int, 2> pipe_fds{-1, -1};
    if (::pipe(pipe_fds.data()) != 0) {
        throw CatalogLoadError("failed to create GNU Radio 4 reflection pipe for block: " + id);
    }

    const pid_t pid = ::fork();
    if (pid == -1) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        throw CatalogLoadError("failed to fork GNU Radio 4 reflection worker for block: " + id);
    }

    if (pid == 0) {
        ::close(pipe_fds[0]);
        ::alarm(10); // Bound default-instance discovery, including a stuck constructor.
        try {
            const auto descriptor = reflect_block(loader, id);
            auto value = block_to_json(descriptor);
            if (descriptor.canonical_type) value["canonical_type"] = *descriptor.canonical_type;
            const auto payload = value.dump();
            write_all(pipe_fds[1], payload);
            ::close(pipe_fds[1]);
            _exit(0);
        } catch (...) {
            ::close(pipe_fds[1]);
            _exit(2);
        }
    }

    ::close(pipe_fds[1]);
    std::string payload;
    std::array<char, 4096> buffer{};
    while (true) {
        const auto count = ::read(pipe_fds[0], buffer.data(), buffer.size());
        if (count == 0) {
            break;
        }
        if (count < 0) {
            ::close(pipe_fds[0]);
            int status = 0;
            (void)::waitpid(pid, &status, 0);
            throw CatalogLoadError("failed to read GNU Radio 4 reflection payload for block: " + id);
        }
        payload.append(buffer.data(), static_cast<std::size_t>(count));
    }
    ::close(pipe_fds[0]);

    int status = 0;
    if (::waitpid(pid, &status, 0) == -1) {
        throw CatalogLoadError("failed to wait for GNU Radio 4 reflection worker for block: " + id);
    }
    if (WIFSIGNALED(status)) {
        std::ostringstream message;
        message << "GNU Radio 4 block reflection crashed for block " << id << " (signal " << WTERMSIG(status) << ")";
        throw CatalogLoadError(message.str());
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw CatalogLoadError("GNU Radio 4 block reflection failed for block: " + id);
    }
    if (payload.empty()) {
        throw CatalogLoadError("GNU Radio 4 block reflection returned empty payload for block: " + id);
    }

    try {
        return parse_block_descriptor(payload);
    } catch (const std::exception& error) {
        throw CatalogLoadError("GNU Radio 4 block reflection returned invalid payload for block " + id + ": " +
                               error.what());
    }
}

#endif  // GR4CP_REFLECT_IN_WORKER

#if !defined(__EMSCRIPTEN__)

void throw_on_failed_plugins(const gr::PluginLoader& loader) {
    if (const auto failures = runtime::load_failures(loader); !failures.empty()) {
        const auto& [path, error] = failures.front();
        throw CatalogLoadError("failed to load GNU Radio 4 plugin library (" + path + ": " + error + ")");
    }
}

#endif  // !defined(__EMSCRIPTEN__)

std::vector<domain::BlockDescriptor> reflect_all(const std::vector<std::string>& ids,
                                                 const std::function<domain::BlockDescriptor(const std::string&)>& reflect) {
    std::vector<domain::BlockDescriptor> descriptors;
    descriptors.reserve(ids.size());
    for (const auto& id : ids) {
        try {
            descriptors.push_back(reflect(id));
        } catch (const CatalogLoadError& error) {
            std::cerr << "Skipping GNU Radio 4 block from catalog: " << error.what() << '\n';
        }
    }
    if (descriptors.empty()) {
        throw CatalogLoadError("GNU Radio 4 catalog reflection produced no usable blocks");
    }
    return descriptors;
}

}  // namespace

namespace detail {

std::string derive_category_from_block_id(std::string_view id) {
    id = id.substr(0, id.find('<'));
    std::vector<std::string_view> segments;
    std::size_t start = 0;
    while (start <= id.size()) {
        const auto separator = id.find("::", start);
        const auto token = id.substr(start, separator == std::string_view::npos ? id.size() - start : separator - start);
        if (!token.empty()) {
            segments.push_back(token);
        }
        if (separator == std::string_view::npos) {
            break;
        }
        start = separator + 2;
    }

    if (!segments.empty() && segments.front() == "gr") {
        segments.erase(segments.begin());
    }

    if (segments.size() < 2) {
        return "Uncategorized";
    }

    segments.pop_back();

    std::string category;
    for (const auto segment : segments) {
        if (!category.empty()) {
            category += "/";
        }
        category.append(segment);
    }

    return category.empty() ? "Uncategorized" : category;
}

}  // namespace detail

Gr4BlockCatalogProvider::Gr4BlockCatalogProvider(std::shared_ptr<gr::PluginLoader> loader) : loader_(std::move(loader)) {}

std::vector<domain::BlockDescriptor> Gr4BlockCatalogProvider::listDeclaredTypes() const {
#if !defined(__EMSCRIPTEN__)
    throw_on_failed_plugins(*loader_);
#endif
    const auto blocks = loader_->availableBlocks();
    if (blocks.empty()) {
        throw CatalogLoadError("GNU Radio 4 plugin loader found no registered blocks");
    }
    return reflect_all(blocks, [this](const std::string& id) { return describe_registered_block(registered_type(*loader_, id), id); });
}

std::vector<domain::BlockDescriptor> Gr4BlockCatalogProvider::list() const {
    return listDeclaredTypes();
}

domain::BlockDescriptor Gr4BlockCatalogProvider::observeDefaultInstance(const std::string& id) const {
#if GR4CP_REFLECT_IN_WORKER
    return reflect_block_in_subprocess(*loader_, id);
#else
    try {
        return reflect_block(*loader_, id);
    } catch (...) {
        throw CatalogLoadError("Default-instance observation unavailable for " + id);
    }
#endif
}

}  // namespace gr4cp::catalog
