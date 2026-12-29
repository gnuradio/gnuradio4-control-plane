#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace gr4cp::domain {

using BlockParameterConstraint = std::variant<bool, std::int64_t, double, std::string>;
// Defaults have the same wire values as settings reads, including lists, maps and complex numbers.
using BlockParameterDefault = nlohmann::json;

enum class BlockPortCardinalityKind {
    Fixed = 0,
    Dynamic,
};

struct BlockPortDescriptor {
    std::string name;
    std::string type;
    BlockPortCardinalityKind cardinality_kind{BlockPortCardinalityKind::Fixed};
    std::optional<int> schema_version;
    std::optional<std::string> collection_kind;  // single, fixed or dynamic
    std::optional<int> fixed_extent;
    std::optional<std::string> port_kind;  // stream or message
    std::optional<bool> is_optional;
    std::optional<bool> is_synchronous;
    std::optional<int> current_port_count;   // observed only
    std::optional<int> expected_port_count;  // derived from a declared setting default
    std::optional<int> min_port_count;
    std::optional<int> max_port_count;
    std::optional<std::string> count_source;  // setting, snapshot or unknown for collections
    std::optional<std::string> size_parameter;

    bool operator==(const BlockPortDescriptor&) const = default;

    BlockPortDescriptor() = default;

    BlockPortDescriptor(std::string name_, std::string type_) : name(std::move(name_)), type(std::move(type_)) {}
};

struct BlockParameterDescriptor {
    std::string name;
    std::string type;
    bool required{false};
    BlockParameterDefault default_value = nullptr;
    std::optional<BlockParameterDefault> observed_value;
    bool runtime_default = false;
    std::string summary;
    std::optional<std::string> runtime_mutability;
    std::optional<std::string> value_kind;
    std::optional<std::vector<std::string>> enum_choices;
    std::optional<std::string> enum_type;
    std::optional<std::string> declared_type;
    std::optional<std::string> update_policy;
    std::optional<std::string> unit;
    std::optional<BlockParameterConstraint> minimum;
    std::optional<BlockParameterConstraint> maximum;
    std::optional<bool> minimum_excluded;
    std::optional<bool> maximum_excluded;
    std::optional<std::vector<BlockParameterConstraint>> one_of;
    std::optional<std::string> limits;

    bool operator==(const BlockParameterDescriptor&) const = default;

    BlockParameterDescriptor() = default;

    BlockParameterDescriptor(std::string name_,
                             std::string type_,
                             bool required_,
                             BlockParameterDefault default_value_,
                             std::string summary_)
        : name(std::move(name_)),
          type(std::move(type_)),
          required(required_),
          default_value(std::move(default_value_)),
          summary(std::move(summary_)) {}
};

struct BlockDescriptor {
    std::string id;
    std::optional<std::string> canonical_type;
    std::string name;
    std::string category;
    std::string summary;
    std::vector<BlockPortDescriptor> inputs;
    std::vector<BlockPortDescriptor> outputs;
    std::vector<BlockParameterDescriptor> parameters;

    bool operator==(const BlockDescriptor&) const = default;
};

}  // namespace gr4cp::domain
