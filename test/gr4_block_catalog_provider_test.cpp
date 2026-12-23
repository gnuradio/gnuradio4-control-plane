#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <complex>

#if defined(GR4CP_HAVE_GNURADIO4)

#include <gnuradio-4.0/PluginLoader.hpp>

#include "gr4cp/catalog/gr4_block_catalog_provider.hpp"
#include "gr4cp/catalog/gr4_block_catalog_provider_detail.hpp"
#include "test_plugin_loader.hpp"

namespace {

template<bool Fails>
struct DiscoveryFixture : gr::Block<DiscoveryFixture<Fails>> {
    using Description = gr::Doc<"documented without construction">;
    inline static int constructions = 0;
    gr::PortOut<float> out;
    struct Settings {
        gr::Annotated<float, gr::Doc<"documented gain">> gain = 2.5f;
        gr::Annotated<std::string, gr::RuntimeDefault> serial{};
        GR_MAKE_REFLECTABLE(Settings, gain, serial);
    } settings;
    GR_MAKE_REFLECTABLE(DiscoveryFixture, out, settings);
    float processOne() const noexcept { return settings.gain; }
    explicit DiscoveryFixture(gr::property_map parameters = {}) : gr::Block<DiscoveryFixture<Fails>>(std::move(parameters)) {
        ++constructions;
        settings.gain = 7.f;
        if constexpr (Fails) throw std::runtime_error("device unavailable");
    }
};

TEST(Gr4BlockCatalogProviderTest, StaticDiscoveryAndFailedInstanceEnrichment) {
    gr::BlockRegistry blocks;
    gr::SchedulerRegistry schedulers;
    ASSERT_TRUE(blocks.insert<DiscoveryFixture<true>>("=test::Unavailable"));
    ASSERT_TRUE(blocks.insert<DiscoveryFixture<false>>("=test::Available"));
    auto loader = std::make_shared<gr::PluginLoader>(blocks, schedulers, std::span<const std::string>{});
    gr4cp::catalog::Gr4BlockCatalogProvider provider(loader);
    const auto declared = provider.listDeclaredTypes();
    EXPECT_EQ(DiscoveryFixture<true>::constructions, 0);
    EXPECT_EQ(DiscoveryFixture<false>::constructions, 0);
    const auto verify = [](const auto& catalog, std::string_view id, double expected) {
        const auto block = std::find_if(catalog.begin(), catalog.end(), [&](const auto& value) { return value.id == id; });
        ASSERT_NE(block, catalog.end());
        EXPECT_EQ(block->summary, "documented without construction");
        const auto gain = std::find_if(block->parameters.begin(), block->parameters.end(), [](const auto& value) { return value.name == "gain"; });
        ASSERT_NE(gain, block->parameters.end());
        EXPECT_EQ(gain->summary, "documented gain");
        EXPECT_FALSE(gain->runtime_mutability);
        EXPECT_EQ(gain->default_value, expected);
        EXPECT_FALSE(gain->runtime_default);
        const auto serial = std::ranges::find(block->parameters, "serial", &gr4cp::domain::BlockParameterDescriptor::name);
        ASSERT_NE(serial, block->parameters.end());
        EXPECT_TRUE(serial->runtime_default);
        EXPECT_TRUE(serial->default_value.is_null());
    };
    verify(declared, "test::Unavailable", 2.5);
    const auto ordinary = provider.list();
    EXPECT_EQ(ordinary, declared);
    verify(ordinary, "test::Available", 2.5);
    EXPECT_EQ(DiscoveryFixture<true>::constructions, 0);
    EXPECT_EQ(DiscoveryFixture<false>::constructions, 0);
    EXPECT_THROW(provider.observeDefaultInstance("test::Unavailable"), gr4cp::catalog::CatalogLoadError);
    verify(std::vector{provider.observeDefaultInstance("test::Available")}, "test::Available", 7.);
    EXPECT_EQ(provider.list(), declared);
}

TEST(Gr4BlockCatalogProviderTest, FallbackCategoryDerivationPreservesNamespacePath) {
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr::incubator::analog::QuadratureDemod"),
              "incubator/analog");
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr::incubator::http::HttpTimeSeriesSink"),
              "incubator/http");
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr::basic::SignalGenerator<float32>"),
              "basic");
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr::studio::StudioSeriesSink<float32>"),
              "studio");
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr::blocks::math::MathOpImpl<float32, std::multiplies<float32>>"),
              "blocks/math");
}

TEST(Gr4BlockCatalogProviderTest, TooShortIdsFallbackToUncategorized) {
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr"), "Uncategorized");
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("gr::OnlyType"), "Uncategorized");
    EXPECT_EQ(gr4cp::catalog::detail::derive_category_from_block_id("OnlyType"), "Uncategorized");
}

TEST(Gr4BlockCatalogProviderTest, ListLoadsCatalogFromGNUradio4) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    std::vector<gr4cp::domain::BlockDescriptor> blocks;
    try {
        blocks = provider.list();
    } catch (const gr4cp::catalog::CatalogLoadError& error) {
        GTEST_SKIP() << error.what();
    }

    ASSERT_FALSE(blocks.empty());
    EXPECT_FALSE(blocks.front().id.empty());
    EXPECT_FALSE(blocks.front().name.empty());
    EXPECT_FALSE(blocks.front().category.empty());
}

TEST(Gr4BlockCatalogProviderTest, CatalogContainsStableBlockShape) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    std::vector<gr4cp::domain::BlockDescriptor> blocks;
    try {
        blocks = provider.list();
    } catch (const gr4cp::catalog::CatalogLoadError& error) {
        GTEST_SKIP() << error.what();
    }
    const auto it = std::find_if(blocks.begin(), blocks.end(), [](const auto& block) {
        return !block.inputs.empty() || !block.outputs.empty() || !block.parameters.empty();
    });

    ASSERT_NE(it, blocks.end());
    EXPECT_FALSE(it->id.empty());
    EXPECT_FALSE(it->name.empty());
    EXPECT_FALSE(it->category.empty());
}

TEST(Gr4BlockCatalogProviderTest, ProviderUsesNamespacePathFallbackCategoryWhenNoExplicitMetadataExists) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    std::vector<gr4cp::domain::BlockDescriptor> blocks;
    try {
        blocks = provider.list();
    } catch (const gr4cp::catalog::CatalogLoadError& error) {
        GTEST_SKIP() << error.what();
    }

    const auto signal_generator = std::find_if(blocks.begin(), blocks.end(), [](const auto& block) {
        return block.id == "gr::blocks::basic::SignalGenerator<float32>";
    });
    ASSERT_NE(signal_generator, blocks.end());
    EXPECT_EQ(signal_generator->category, "blocks/basic");
}

TEST(Gr4BlockCatalogProviderTest, BlockDetailsIncludeBuiltinParametersAndExtendedMetadata) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    std::vector<gr4cp::domain::BlockDescriptor> blocks;
    try {
        blocks = provider.list();
    } catch (const gr4cp::catalog::CatalogLoadError& error) {
        GTEST_SKIP() << error.what();
    }

    const auto block_it = std::find_if(blocks.begin(), blocks.end(), [](const auto& block) {
        return block.id == "gr::blocks::basic::SignalGenerator<float32>";
    });
    ASSERT_NE(block_it, blocks.end());
    EXPECT_FALSE(block_it->summary.empty());

    const auto parameter_by_name = [&](std::string_view name) -> const gr4cp::domain::BlockParameterDescriptor* {
        const auto it = std::find_if(block_it->parameters.begin(), block_it->parameters.end(), [&](const auto& parameter) {
            return parameter.name == name;
        });
        return it == block_it->parameters.end() ? nullptr : &*it;
    };

    const auto* unique_name = parameter_by_name("unique_name");
    const auto* compute_domain = parameter_by_name("compute_domain");
    const auto* disconnect_on_done = parameter_by_name("disconnect_on_done");
    const auto* input_chunk_size = parameter_by_name("input_chunk_size");
    const auto* output_chunk_size = parameter_by_name("output_chunk_size");
    const auto* stride = parameter_by_name("stride");
    const auto* name = parameter_by_name("name");
    EXPECT_EQ(parameter_by_name("ui_constraints"), nullptr);

    ASSERT_NE(unique_name, nullptr);
    ASSERT_NE(compute_domain, nullptr);
    ASSERT_NE(disconnect_on_done, nullptr);
    ASSERT_NE(input_chunk_size, nullptr);
    ASSERT_NE(output_chunk_size, nullptr);
    ASSERT_NE(stride, nullptr);
    ASSERT_NE(name, nullptr);

    EXPECT_EQ(unique_name->runtime_mutability, std::optional<std::string>("immutable"));
    EXPECT_FALSE(compute_domain->runtime_mutability.has_value());
    EXPECT_FALSE(disconnect_on_done->runtime_mutability.has_value());
    EXPECT_EQ(input_chunk_size->runtime_mutability, std::optional<std::string>("read_only"));
    EXPECT_EQ(output_chunk_size->runtime_mutability, std::optional<std::string>("read_only"));
    EXPECT_EQ(stride->runtime_mutability, std::optional<std::string>("read_only"));
    EXPECT_EQ(name->runtime_mutability, std::optional<std::string>("immutable"));

    const auto* amplitude = parameter_by_name("amplitude");
    const auto* signal_type = parameter_by_name("signal_type");
    ASSERT_NE(amplitude, nullptr);
    ASSERT_NE(signal_type, nullptr);
    EXPECT_FALSE(amplitude->runtime_mutability.has_value());
    EXPECT_TRUE(amplitude->value_kind == std::optional<std::string>("scalar") || !amplitude->value_kind.has_value());
    EXPECT_FALSE(amplitude->enum_choices.has_value());
    EXPECT_FALSE(amplitude->enum_type.has_value());

    EXPECT_EQ(signal_type->type, "string");
    EXPECT_EQ(signal_type->summary, "signal type");
    EXPECT_EQ(signal_type->enum_choices,
              std::optional<std::vector<std::string>>(
                  std::vector<std::string>{"constant", "sin", "cos", "square", "saw", "triangle", "fast_sin", "fast_cos", "uniform_noise", "triangular_noise", "gaussian_noise"}));
    EXPECT_TRUE(signal_type->enum_type.has_value());
    EXPECT_FALSE(signal_type->enum_type->empty());
}

gr4cp::domain::BlockPortDescriptor collection(const char* name, int size = 0) {
    gr4cp::domain::BlockPortDescriptor port{name, "float32"};
    port.cardinality_kind = gr4cp::domain::BlockPortCardinalityKind::Dynamic;
    port.current_port_count = size;
    return port;
}

TEST(Gr4BlockCatalogProviderTest, CountsUseExactKeysAndIndependentBounds) {
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("a"), collection("b"), collection("inputs", 3)};
    block.outputs = {collection("c")};
    block.parameters = {{"Width", "int", false, 0, ""}, {"height", "int", false, 4, ""},
                        {"n_inputs", "int", false, 99, ""}};
    gr::property_map meta{
        {"Width::port_count_for", std::vector<std::string>{"a", "c"}},
        {"Width::maximum", 32U}, {"Width::default", std::uint64_t{0}},
        {"height::default", 4},
        {"height::port_count_for", "b"},
        {"height::minimum", 1U}, {"height::minimum_excluded", true},
        {"height::maximum", 6U}, {"height::maximum_excluded", true},
    };
    gr4cp::catalog::detail::resolve_collection_counts(block, meta);
    for (const auto* port : {&block.inputs[0], &block.outputs[0]}) {
        EXPECT_EQ(port->count_source, "setting");
        EXPECT_EQ(port->size_parameter, "Width");
        EXPECT_FALSE(port->min_port_count);
        EXPECT_EQ(port->max_port_count, 32);
        EXPECT_EQ(port->expected_port_count, 0);
    }
    EXPECT_EQ(block.inputs[1].size_parameter, "height");
    EXPECT_EQ(block.inputs[1].min_port_count, 2);
    EXPECT_EQ(block.inputs[1].max_port_count, 5);
    EXPECT_EQ(block.inputs[1].current_port_count, 0);
    EXPECT_EQ(block.inputs[1].expected_port_count, 4);
    EXPECT_FALSE(block.inputs[2].expected_port_count);
    EXPECT_EQ(block.inputs[2].count_source, "snapshot");
    EXPECT_FALSE(block.inputs[2].size_parameter);
    EXPECT_FALSE(block.inputs[2].min_port_count);
    EXPECT_FALSE(block.inputs[2].max_port_count);
}

TEST(Gr4BlockCatalogProviderTest, AmbiguousAndMalformedCountsSupplyNoHint) {
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("both"), collection("twice"), collection("orphan"), collection("bad")};
    block.outputs = {collection("both")};
    block.parameters = {{"x", "int", false, 1, ""}, {"y", "int", false, 2, ""}};
    gr4cp::catalog::detail::resolve_collection_counts(block, {
        {"x::port_count_for", std::vector<std::string>{"both", "twice"}},
        {"y::port_count_for", "twice"}, {"missing::port_count_for", "orphan"},
        {"bad::port_count_for", false},
    });
    for (const auto& port : block.inputs) {
        EXPECT_EQ(port.count_source, "unknown");
        EXPECT_FALSE(port.size_parameter);
    }
    EXPECT_EQ(block.outputs[0].count_source, "unknown");
}

TEST(Gr4BlockCatalogProviderTest, MalformedTargetListCannotHideASecondOwner) {
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("inputs", 2)};
    block.outputs = {collection("outputs")};
    block.parameters = {{"width", "int", false, 4, ""}, {"other", "int", false, 3, ""}};
    gr4cp::catalog::detail::resolve_collection_counts(block, {
        {"width::port_count_for", "inputs"},
        {"width::maximum", 32U},
        {"other::port_count_for", std::vector<std::string>{"inputs", ""}},
    });
    const auto& port = block.inputs.front();
    EXPECT_EQ(port.count_source, "unknown");
    EXPECT_FALSE(port.size_parameter);
    EXPECT_FALSE(port.max_port_count);
    EXPECT_EQ(port.current_port_count, 2);
    EXPECT_EQ(block.outputs.front().count_source, "snapshot");
}

TEST(Gr4BlockCatalogProviderTest, MixedTargetListInvalidatesOnlyTheNamedCollections) {
    using gr::pmt::Value;
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("inputs"), collection("side")};
    block.outputs = {collection("outputs"), collection("other")};
    block.parameters = {{"width", "int", false, 0, ""}, {"bad", "int", false, 3, ""}};
    gr4cp::catalog::detail::resolve_collection_counts(block, {
        {"bad::port_count_for", gr::Tensor<Value>{Value("inputs"), Value(3), Value("outputs")}},
        {"width::port_count_for", std::vector<std::string>{"inputs", "side", "other"}},
    });
    for (const auto* port : {&block.inputs[0], &block.outputs[0]}) {
        EXPECT_EQ(port->count_source, "unknown");
        EXPECT_FALSE(port->size_parameter);
    }
    for (const auto* port : {&block.inputs[1], &block.outputs[1]}) {
        EXPECT_EQ(port->count_source, "setting");
        EXPECT_EQ(port->size_parameter, "width");
    }
}

TEST(Gr4BlockCatalogProviderTest, UnknownOrInvalidDefaultsDoNotPredictCounts) {
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("a", 3)};
    block.parameters = {{"x", "int", false, nullptr, ""}};
    gr::property_map meta{{"x::port_count_for", "a"}, {"x::maximum", 4}, {"x::maximum_excluded", true}};
    for (const auto& value : {gr::pmt::Value(), gr::pmt::Value(-1), gr::pmt::Value(4), gr::pmt::Value(UINT64_MAX)}) {
        meta["x::default"] = value;
        gr4cp::catalog::detail::resolve_collection_counts(block, meta);
        EXPECT_FALSE(block.inputs.front().expected_port_count);
        EXPECT_EQ(block.inputs.front().current_port_count, 3);
    }
}

TEST(Gr4BlockCatalogProviderTest, WideBoundsDoNotWrap) {
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("a"), collection("b")};
    block.parameters = {{"x", "int", false, 0, ""}, {"y", "int", false, 1, ""}};
    gr4cp::catalog::detail::resolve_collection_counts(block, {
        {"x::port_count_for", "a"}, {"x::minimum", 1}, {"x::maximum", UINT64_MAX},
        {"y::port_count_for", "b"}, {"y::maximum", std::uint64_t{INT_MAX} + 1}, {"y::maximum_excluded", true},
    });
    EXPECT_FALSE(block.inputs[0].max_port_count);
    EXPECT_EQ(block.inputs[1].max_port_count, INT_MAX);
}

TEST(Gr4BlockCatalogProviderTest, DynamicPortCollectionsExposeCollectionMetadata) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    std::vector<gr4cp::domain::BlockDescriptor> blocks;
    try {
        blocks.push_back(provider.observeDefaultInstance("gr::blocks::math::Add<float32>"));
    } catch (const gr4cp::catalog::CatalogLoadError& error) {
        GTEST_SKIP() << error.what();
    }

    const auto block_it = std::find_if(blocks.begin(), blocks.end(), [](const auto& block) {
        return block.id.find("Add<") != std::string::npos &&
               std::any_of(block.inputs.begin(), block.inputs.end(), [](const auto& port) {
                   return port.cardinality_kind == gr4cp::domain::BlockPortCardinalityKind::Dynamic;
               });
    });
    ASSERT_NE(block_it, blocks.end());

    const auto port_it = std::find_if(block_it->inputs.begin(), block_it->inputs.end(), [](const auto& port) {
        return port.cardinality_kind == gr4cp::domain::BlockPortCardinalityKind::Dynamic;
    });
    ASSERT_NE(port_it, block_it->inputs.end());
    EXPECT_EQ(port_it->name, "in");
    EXPECT_FALSE(port_it->type.empty());
    EXPECT_EQ(port_it->cardinality_kind, gr4cp::domain::BlockPortCardinalityKind::Dynamic);
    EXPECT_TRUE(port_it->current_port_count.has_value());
    EXPECT_EQ(port_it->count_source, "setting");
    EXPECT_EQ(port_it->min_port_count, 1);
    EXPECT_EQ(port_it->max_port_count, 32);
    EXPECT_EQ(port_it->size_parameter, "n_inputs");
}

}  // namespace

#endif
