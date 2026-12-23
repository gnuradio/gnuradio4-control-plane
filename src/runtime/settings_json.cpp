#include "settings_json.hpp"

#include <complex>
#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include <nlohmann/json.hpp>

namespace gr4cp::runtime {
namespace {

using Json = nlohmann::json;

template <typename T>
struct is_complex : std::false_type {};

template <typename T>
struct is_complex<std::complex<T>> : std::true_type {};

// Converts a scalar, a complex number or a string to JSON. An empty value becomes null. A 64-bit integer becomes its
// decimal string, which a client that parses every JSON number as a double reads exactly.
template <typename T>
nlohmann::json scalar_to_json(const T& item) {
    if constexpr (std::same_as<T, std::monostate>) {
        return nullptr;
    } else if constexpr (std::same_as<T, std::int64_t> || std::same_as<T, std::uint64_t>) {
        return std::to_string(item);
    } else if constexpr (is_complex<T>::value) {
        return nlohmann::json{{"real", item.real()}, {"imag", item.imag()}};
    } else if constexpr (std::same_as<T, std::string> || std::same_as<T, std::pmr::string> ||
                         std::same_as<T, std::string_view>) {
        return std::string(item);
    } else {
        return item;
    }
}

}  // namespace

Json property_map_to_json(const gr::property_map& value) {
    auto result = Json::object();
    for (const auto& [key, item] : value) {
        result[std::string(key)] = pmt_value_to_json(item);
    }
    return result;
}

Json pmt_value_to_json(const gr::pmt::Value& value) {
    Json result;
    gr::pmt::ValueVisitor([&result](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (gr::is_tensor<T>) {
            result = Json::array();
            for (const auto& element : item) {
                if constexpr (std::same_as<typename T::value_type, gr::pmt::Value>) {
                    result.push_back(pmt_value_to_json(element));
                } else {
                    result.push_back(scalar_to_json(static_cast<typename T::value_type>(element)));
                }
            }
        } else if constexpr (std::same_as<T, gr::property_map>) {
            result = property_map_to_json(item);
        } else {
            result = scalar_to_json(item);
        }
    }).visit(value);
    return result;
}

}  // namespace gr4cp::runtime
