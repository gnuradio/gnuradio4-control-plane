#pragma once

#include <set>
#include <string>
#include <string_view>

#include <gnuradio-4.0/Tag.hpp>

#include "gr4cp/domain/block_catalog.hpp"

namespace gr4cp::catalog::detail {

std::vector<domain::BlockParameterDescriptor> describe_parameters(const gr::property_map& held,
                                                                  const std::set<std::string>& writable,
                                                                  const gr::property_map& meta, bool observed = true);

void resolve_collection_counts(domain::BlockDescriptor& block, const gr::property_map& meta);

std::string derive_category_from_block_id(std::string_view id);

}  // namespace gr4cp::catalog::detail
