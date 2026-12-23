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

// Catalog counts are nonnegative ints. Adjust an open integer endpoint only when
// the inclusive result fits, including an excluded upper bound of INT_MAX + 1.
std::optional<int> count_value(const gr::property_map& meta, const std::string& key, int open_adjustment = 0) {
    const auto bound = meta.find(key);
    if (bound == meta.end() || !bound->second.is_integral()) {
        return std::nullopt;
    }
    const auto flag = meta.find(key + "_excluded");
    const bool excluded = flag != meta.end() && flag->second.value_or(false);
    const int adjustment = excluded ? open_adjustment : 0;
    std::optional<int> result;
    gr::pmt::ValueVisitor([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::integral<T> && !std::same_as<T, bool>) {
            if (std::cmp_greater_equal(value, -adjustment) &&
                std::cmp_less_equal(value, std::int64_t{std::numeric_limits<int>::max()} - adjustment)) {
                result = static_cast<int>(static_cast<std::int64_t>(value) + adjustment);
            }
        }
    }).visit(bound->second);
    return result;
}

template<typename T>
const T* schema_field(const gr::property_map& map, std::string_view key) {
    const auto it = map.find(key);
    return it == map.end() ? nullptr : it->second.get_if<T>();
}

const gr::property_map* port_schema(const gr::property_map& meta) {
    const auto* schema = schema_field<gr::property_map>(meta, "gr:port_schema");
    if (!schema) {
        return nullptr;
    }
    const auto* version = schema_field<std::uint32_t>(*schema, "version");
    if (!version || *version != 1 || !schema_field<gr::property_map>(*schema, "inputs") ||
        !schema_field<gr::property_map>(*schema, "outputs")) {
        return nullptr;
    }
    return schema;
}

void apply_declaration(domain::BlockPortDescriptor& port, const gr::property_map& entry) {
    const auto type = parameter_meta_string(entry, "", "type");
    const auto shape = parameter_meta_string(entry, "", "collection_kind");
    const auto kind = parameter_meta_string(entry, "", "port_kind");
    const auto* optional = schema_field<bool>(entry, "is_optional");
    const auto* synchronous = schema_field<bool>(entry, "is_synchronous");
    const bool single = port.cardinality_kind == domain::BlockPortCardinalityKind::Fixed;

    // A malformed declaration must not overwrite observations or turn a collection into a scalar.
    if (!type || type->empty() || (!port.type.empty() && port.type != *type) ||
        (shape != "single" && shape != "fixed" && shape != "dynamic") || (shape == "single") != single ||
        (kind != "stream" && kind != "message") || !optional || !synchronous ||
        (port.port_kind && port.port_kind != kind) || (port.is_optional && port.is_optional != *optional) ||
        (port.is_synchronous && port.is_synchronous != *synchronous)) {
        return;
    }
    if (shape == "fixed") {
        const auto* extent = schema_field<std::uint64_t>(entry, "fixed_extent");
        if (!extent || !std::in_range<int>(*extent) || (port.current_port_count && port.current_port_count != static_cast<int>(*extent))) {
            return;
        }
        port.cardinality_kind = domain::BlockPortCardinalityKind::Fixed;
        port.fixed_extent = static_cast<int>(*extent);
        port.min_port_count = port.max_port_count = port.fixed_extent;
    } else if (entry.contains("fixed_extent")) {
        return;
    }
    port.schema_version = 1;
    port.collection_kind = shape;
    port.type = *type;
    port.port_kind = kind;
    port.is_optional = *optional;
    port.is_synchronous = *synchronous;
}

std::vector<domain::BlockPortDescriptor> declared_ports(const gr::property_map* schema, std::string_view direction) {
    std::vector<domain::BlockPortDescriptor> result;
    const auto* entries = schema ? schema_field<gr::property_map>(*schema, direction) : nullptr;
    if (!entries) return result;
    for (const auto& [name, value] : *entries) {
        const auto* entry = value.get_if<gr::property_map>();
        if (!entry) continue;
        domain::BlockPortDescriptor port;
        port.name = name;
        const auto shape = parameter_meta_string(*entry, "", "collection_kind");
        if (shape != "single") port.cardinality_kind = domain::BlockPortCardinalityKind::Dynamic;
        apply_declaration(port, *entry);
        if (!port.schema_version) continue;
        if (shape == "single") port.min_port_count = port.max_port_count = 1;
        result.push_back(std::move(port));
    }
    // Direction maps are unordered. Older producers can omit the descriptor index.
    std::ranges::sort(result, {}, [&](const auto& port) {
        const auto& entry = *entries->find(port.name)->second.template get_if<gr::property_map>();
        const auto* index = schema_field<std::uint64_t>(entry, "index");
        return std::pair{index ? *index : UINT64_MAX, std::string_view(port.name)};
    });
    return result;
}

void observe_port(domain::BlockPortDescriptor& descriptor, gr::DynamicPort& port) {
    descriptor.type = port.typeName();
    descriptor.port_kind = gr::port::isStream(port.portMaskInfo()) ? "stream" : "message";
    descriptor.is_optional = port.isOptional();
    descriptor.is_synchronous = port.isSynchronous();
}

std::vector<domain::BlockPortDescriptor> to_ports(gr::BlockModel::DynamicPorts& ports,
                                                 const gr::property_map* schema,
                                                 std::string_view direction) {
    const auto* entries = schema ? schema_field<gr::property_map>(*schema, direction) : nullptr;
    std::vector<domain::BlockPortDescriptor> descriptors;
    descriptors.reserve(ports.size());
    for (auto& item : ports) {
        auto& port = descriptors.emplace_back();
        if (auto* single = std::get_if<gr::DynamicPort>(&item)) {
            port.name = single->metaInfo.name;
            observe_port(port, *single);
            port.current_port_count = port.min_port_count = port.max_port_count = 1;
        } else {
            auto& collection = std::get<gr::BlockModel::NamedPortCollection>(item);
            port.name = collection.name;
            if (!collection.ports.empty()) {
                observe_port(port, collection.ports.front());
            }
            port.cardinality_kind = domain::BlockPortCardinalityKind::Dynamic;
            if (std::in_range<int>(collection.ports.size())) {
                port.current_port_count = static_cast<int>(collection.ports.size());
            }
        }
        if (entries) {
            if (const auto* entry = schema_field<gr::property_map>(*entries, port.name)) {
                apply_declaration(port, *entry);
            }
        }
    }
    return descriptors;
}

// Metadata-only keys (notably Status before the first report) have no PMT to inspect.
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

using Constraint = domain::BlockParameterConstraint;

template<typename T>
std::optional<Constraint> constraint_scalar(const T& item) {
    if constexpr (std::same_as<T, bool>) {
        return item;
    } else if constexpr (std::integral<T>) {
        // Preserve integers outside the exact JSON/JavaScript range as decimal strings.
        constexpr std::int64_t safe = (std::int64_t{1} << 53) - 1;
        if (std::cmp_less(item, -safe) || std::cmp_greater(item, safe)) {
            return std::to_string(item);
        }
        return static_cast<std::int64_t>(item);
    } else if constexpr (std::floating_point<T>) {
        if (std::isfinite(item)) return static_cast<double>(item);
    } else if constexpr (std::convertible_to<T, std::string_view>) {
        return std::string(item);
    }
    return std::nullopt;
}

std::optional<Constraint> constraint_value(const gr::pmt::Value& value) {
    std::optional<Constraint> result;
    gr::pmt::ValueVisitor([&](const auto& item) { result = constraint_scalar(item); }).visit(value);
    return result;
}

std::optional<std::vector<Constraint>> constraint_choices(const gr::pmt::Value& value) {
    std::optional<std::vector<Constraint>> result;
    gr::pmt::ValueVisitor([&](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (gr::is_tensor<T>) {
            std::vector<Constraint> choices;
            for (const auto& entry : item) {
                std::optional<Constraint> choice;
                if constexpr (std::same_as<typename T::value_type, gr::pmt::Value>) {
                    choice = constraint_value(entry);
                } else {
                    choice = constraint_scalar(entry);
                }
                if (!choice) return; // Never publish a partial list.
                choices.push_back(std::move(*choice));
            }
            result = std::move(choices);
        }
    }).visit(value);
    return result;
}

gr::RegisteredTypeDescription registered_type(gr::PluginLoader& loader, const std::string& id) {
    auto type = loader.describeBlock(id);
    if (!type || !type->declarations) throw CatalogLoadError("no declarations for registered block: " + id);
    return std::move(*type);
}

domain::BlockDescriptor describe_registered_block(const gr::RegisteredTypeDescription& type, const std::string& id) {
    const auto& declarations = *type.declarations;
    const auto* schema = port_schema(declarations);
    domain::BlockDescriptor descriptor{
        .id = id,
        .canonical_type = type.canonicalName,
        .name = derive_name_from_id(id),
        .category = detail::derive_category_from_block_id(id),
        .summary = parameter_meta_string(declarations, "", "description").value_or(""),
        .inputs = declared_ports(schema, "inputs"),
        .outputs = declared_ports(schema, "outputs"),
        .parameters = detail::describe_parameters({}, {}, declarations, false),
    };
    detail::resolve_collection_counts(descriptor, declarations);
    return descriptor;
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
    const auto* schema = port_schema(declarations);
    const auto writable = block->writableMembers();
    descriptor.name = block_name(*block, id);
    descriptor.parameters = detail::describe_parameters(gr::settings::heldValues(block->get()), writable, declarations);
    descriptor.inputs = to_ports(block->dynamicInputPorts(), schema, "inputs");
    descriptor.outputs = to_ports(block->dynamicOutputPorts(), schema, "outputs");
    detail::resolve_collection_counts(descriptor, declarations);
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
    read("schema_version", port.schema_version);
    read("collection_kind", port.collection_kind);
    read("fixed_extent", port.fixed_extent);
    read("port_kind", port.port_kind);
    read("is_optional", port.is_optional);
    read("is_synchronous", port.is_synchronous);
    read("current_port_count", port.current_port_count);
    read("expected_port_count", port.expected_port_count);
    read("min_port_count", port.min_port_count);
    read("max_port_count", port.max_port_count);
    read("count_source", port.count_source);
    read("size_parameter", port.size_parameter);
    return port;
}

Constraint parse_constraint(const nlohmann::json& value) {
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number_integer()) return value.get<std::int64_t>();
    if (value.is_number_float()) return value.get<double>();
    return value.get<std::string>();
}

std::vector<Constraint> parse_choices(const nlohmann::json& values) {
    std::vector<Constraint> result;
    for (const auto& item : values) result.push_back(parse_constraint(item));
    return result;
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
    read("declared_type", parameter.declared_type);
    read("update_policy", parameter.update_policy);
    read("unit", parameter.unit);
    read("limits", parameter.limits);
    read("minimum_excluded", parameter.minimum_excluded);
    read("maximum_excluded", parameter.maximum_excluded);
    if (value.contains("minimum")) parameter.minimum = parse_constraint(value.at("minimum"));
    if (value.contains("maximum")) parameter.maximum = parse_constraint(value.at("maximum"));
    if (value.contains("one_of")) parameter.one_of = parse_choices(value.at("one_of"));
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

std::vector<domain::BlockParameterDescriptor> describe_parameters(const gr::property_map& held,
                                                                  const std::set<std::string>& writable,
                                                                  const gr::property_map& meta, bool observed) {
    auto keys = writable;
    for (const auto& [name, _] : held) keys.emplace(name);
    constexpr std::string_view suffix = "::type";
    for (const auto& [key, value] : meta) {
        if (key.size() > suffix.size() && key.ends_with(suffix) && value.is_string()) {
            keys.emplace(std::string_view(key).substr(0, key.size() - suffix.size()));
        }
    }

    std::vector<domain::BlockParameterDescriptor> descriptors;
    descriptors.reserve(keys.size());
    for (const auto& name : keys) {
        auto& parameter = descriptors.emplace_back();
        parameter.name = name;
        parameter.declared_type = parameter_meta_string(meta, name, "::type");
        if (const auto* runtime_default = schema_field<bool>(meta, name + "::runtime_default")) {
            parameter.runtime_default = *runtime_default;
        }
        const auto& values = observed ? held : meta;
        if (const auto it = values.find(observed ? name : name + "::default"); it != values.end()) {
            parameter.type = parameter_type_name(it->second);
            // An observed sentinel can carry type information without being a usable default.
            if (!parameter.runtime_default) {
                parameter.default_value = runtime::pmt_value_to_json(it->second);
            }
            parameter.value_kind = parameter_value_kind(it->second);
        } else {
            parameter.type = normalized_type(parameter.declared_type.value_or(""));
        }
        parameter.summary = parameter_meta_string(meta, name, "::documentation").value_or("");
        parameter.runtime_mutability = parameter_runtime_mutability(name);
        if (!parameter.runtime_mutability &&
            ((observed && !writable.contains(name)) || parameter_meta_string(meta, name, "::access") == "read_only")) {
            parameter.runtime_mutability = "read_only";
        }
        parameter.update_policy = parameter_meta_string(meta, name, "::update_policy");
        parameter.enum_choices = parameter_enum_choices(meta, name);
        parameter.enum_type = parameter_enum_type(meta, name);
        parameter.unit = parameter_meta_string(meta, name, "::unit");
        parameter.limits = parameter_meta_string(meta, name, "::limits");
        const auto bound = [&](const std::string& key, auto& endpoint, auto& excluded) {
            if (const auto it = meta.find(key); it != meta.end()) {
                endpoint = constraint_value(it->second);
                if (const auto* flag = schema_field<bool>(meta, key + "_excluded"); endpoint && flag) {
                    excluded = *flag;
                }
            }
        };
        bound(name + "::minimum", parameter.minimum, parameter.minimum_excluded);
        bound(name + "::maximum", parameter.maximum, parameter.maximum_excluded);
        if (const auto it = meta.find(name + "::one_of"); it != meta.end()) {
            parameter.one_of = constraint_choices(it->second);
        }
    }
    return descriptors;
}

void resolve_collection_counts(domain::BlockDescriptor& block, const gr::property_map& meta) {
    // A PortCountFor names members without a direction. A name must identify
    // exactly one collection across both lists, even for descriptor overrides.
    std::map<std::string, domain::BlockPortDescriptor*> ports;
    bool has_collections = false;
    for (auto* direction : {&block.inputs, &block.outputs}) {
        for (auto& port : *direction) {
            if (port.cardinality_kind == domain::BlockPortCardinalityKind::Dynamic) {
                port.count_source = "unknown";
                port.expected_port_count.reset();
                port.size_parameter.reset();
                has_collections = true;
            }
            const auto [it, unique] = ports.emplace(port.name, &port);
            if (!unique) {
                it->second = nullptr;
            }
        }
    }
    if (!has_collections) {
        return;
    }

    constexpr std::string_view suffix = "::port_count_for";
    std::map<std::string, std::vector<std::string>> owners;
    bool unreadable_targets = false;
    for (const auto& [key, value] : meta) {
        if (!std::string_view(key).ends_with(suffix)) {
            continue;
        }
        const auto single = value_as_string(value);
        // Treat non-string entries as empty names so a malformed list still
        // disqualifies every recognizable target, even if another key claims it.
        const auto targets = single ? std::vector<std::string>{*single} : value_as_string_list(value, "");
        if (!targets || std::ranges::all_of(*targets, &std::string::empty)) {
            unreadable_targets = true;
            continue;
        }
        const bool malformed = std::ranges::contains(*targets, "");
        for (const auto& target : *targets) {
            if (malformed) {
                if (auto it = ports.find(target); it != ports.end()) {
                    it->second = nullptr;
                }
            } else {
                owners[target].emplace_back(key.data(), key.size() - suffix.size());
            }
        }
    }

    for (const auto& [name, port] : ports) {
        if (!port || port->cardinality_kind != domain::BlockPortCardinalityKind::Dynamic) {
            continue;
        }
        const auto owner = owners.find(name);
        if (owner == owners.end()) {
            if (!unreadable_targets && port->current_port_count) {
                port->count_source = "snapshot";
            }
            continue;
        }
        if (owner->second.size() != 1) {
            continue;
        }
        const auto& key = owner->second.front();
        const auto parameter = std::ranges::find(block.parameters, key, &domain::BlockParameterDescriptor::name);
        if (parameter == block.parameters.end() || parameter->type != "int") {
            continue;
        }
        const auto lower = count_value(meta, key + "::minimum", 1);
        const auto upper = count_value(meta, key + "::maximum", -1);
        if (lower && upper && *lower > *upper) {
            continue;
        }
        port->count_source = "setting";
        port->size_parameter = key;
        port->min_port_count = lower;
        port->max_port_count = upper;
        if (parameter->runtime_default) continue;
        const auto count = count_value(meta, key + "::default");
        if (count && (!lower || *count >= *lower) && (!upper || *count <= *upper) &&
            (!parameter->one_of || std::ranges::contains(*parameter->one_of, Constraint(*count)))) {
            port->expected_port_count = count;
        }
    }
}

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
