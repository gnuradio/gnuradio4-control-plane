#pragma once

#include <gnuradio-4.0/Tag.hpp>
#include <nlohmann/json_fwd.hpp>

namespace gr4cp::runtime {

nlohmann::json property_map_to_json(const gr::property_map& value);
nlohmann::json pmt_value_to_json(const gr::pmt::Value& value);

}  // namespace gr4cp::runtime
