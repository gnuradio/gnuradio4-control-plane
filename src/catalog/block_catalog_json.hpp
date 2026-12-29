#pragma once

#include "gr4cp/domain/block_catalog.hpp"

#include <nlohmann/json.hpp>

namespace gr4cp::catalog {

// The reflection worker, HTTP and Wasm carry the same port fields.
inline nlohmann::json block_port_to_json(const domain::BlockPortDescriptor& port) {
    nlohmann::json body{
        {"name", port.name},
        {"type", port.type},
        {"cardinality_kind", port.cardinality_kind == domain::BlockPortCardinalityKind::Dynamic ? "dynamic" : "fixed"},
    };
    const auto put = [&](const char* key, const auto& field) {
        if (field.has_value()) {
            body[key] = *field;
        }
    };
    put("schema_version", port.schema_version);
    put("collection_kind", port.collection_kind);
    put("fixed_extent", port.fixed_extent);
    put("port_kind", port.port_kind);
    put("is_optional", port.is_optional);
    put("is_synchronous", port.is_synchronous);
    put("current_port_count", port.current_port_count);
    put("expected_port_count", port.expected_port_count);
    put("min_port_count", port.min_port_count);
    put("max_port_count", port.max_port_count);
    put("count_source", port.count_source);
    put("size_parameter", port.size_parameter);
    return body;
}

inline nlohmann::json block_parameter_to_json(const domain::BlockParameterDescriptor& parameter) {
    nlohmann::json body{
        {"name", parameter.name},
        {"type", parameter.type},
        {"required", parameter.required},
        {"default", parameter.default_value},
        {"summary", parameter.summary},
    };
    const auto put = [&](const char* key, const auto& field) {
        if (field.has_value()) {
            body[key] = *field;
        }
    };
    if (parameter.runtime_default) body["runtime_default"] = true;
    put("runtime_mutability", parameter.runtime_mutability);
    put("value_kind", parameter.value_kind);
    put("enum_choices", parameter.enum_choices);
    put("enum_type", parameter.enum_type);
    return body;
}

inline nlohmann::json block_to_json(const domain::BlockDescriptor& block) {
    auto inputs = nlohmann::json::array();
    for (const auto& input : block.inputs) {
        inputs.push_back(block_port_to_json(input));
    }

    auto outputs = nlohmann::json::array();
    for (const auto& output : block.outputs) {
        outputs.push_back(block_port_to_json(output));
    }

    auto parameters = nlohmann::json::array();
    for (const auto& parameter : block.parameters) {
        parameters.push_back(block_parameter_to_json(parameter));
    }

    return nlohmann::json{
        {"id", block.id},
        {"name", block.name},
        {"category", block.category},
        {"summary", block.summary},
        {"inputs", std::move(inputs)},
        {"outputs", std::move(outputs)},
        {"parameters", std::move(parameters)},
    };
}

inline nlohmann::json blocks_to_json(const std::vector<domain::BlockDescriptor>& blocks) {
    auto body = nlohmann::json::array();
    for (const auto& block : blocks) {
        body.push_back(block_to_json(block));
    }
    return body;
}

}  // namespace gr4cp::catalog
