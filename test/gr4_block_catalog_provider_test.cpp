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
        gr::Annotated<float, gr::Doc<"documented gain">, gr::Unit<"dB">, gr::Limits<gr::Min<0.f>, gr::Max<10.f>>> gain = 2.5f;
        gr::Annotated<std::string, gr::RuntimeDefault> serial{};
        bool enabled = false;
        gr::Annotated<int, gr::StoppedOnly, gr::Limits<gr::OneOf<0, 2, 8>>> count = 0;
        std::uint64_t wide = UINT64_MAX;
        std::string label{};
        GR_MAKE_REFLECTABLE(Settings, gain, serial, enabled, count, label, wide);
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
    const auto verify = [](const auto& catalog, std::string_view id, std::optional<double> observed) {
        const auto block = std::find_if(catalog.begin(), catalog.end(), [&](const auto& value) { return value.id == id; });
        ASSERT_NE(block, catalog.end());
        EXPECT_EQ(block->summary, "documented without construction");
        EXPECT_TRUE(block->inputs.empty());
        ASSERT_EQ(block->outputs.size(), 1U);
        EXPECT_EQ(block->outputs.front().name, "out");
        EXPECT_EQ(block->outputs.front().type, "float32");
        const auto gain = std::find_if(block->parameters.begin(), block->parameters.end(), [](const auto& value) { return value.name == "gain"; });
        ASSERT_NE(gain, block->parameters.end());
        EXPECT_EQ(gain->summary, "documented gain");
        EXPECT_FALSE(gain->runtime_mutability);
        EXPECT_EQ(gain->default_value, 2.5);
        EXPECT_EQ(gain->observed_value.has_value(), observed.has_value());
        if (observed) EXPECT_EQ(gain->observed_value, nlohmann::json(*observed));
        EXPECT_EQ(gain->declared_type, "float32");
        EXPECT_EQ(gain->unit, "dB");
        EXPECT_EQ(gain->minimum, gr4cp::domain::BlockParameterConstraint(0.0));
        EXPECT_EQ(gain->maximum, gr4cp::domain::BlockParameterConstraint(10.0));
        EXPECT_EQ(gain->minimum_excluded, false);
        EXPECT_FALSE(gain->update_policy);
        const auto count = std::ranges::find(block->parameters, "count", &gr4cp::domain::BlockParameterDescriptor::name);
        ASSERT_NE(count, block->parameters.end());
        EXPECT_EQ(count->update_policy, "stopped");
        EXPECT_EQ(count->one_of, (std::vector<gr4cp::domain::BlockParameterConstraint>{0, 2, 8}));
        EXPECT_FALSE(gain->runtime_default);
        const auto serial = std::ranges::find(block->parameters, "serial", &gr4cp::domain::BlockParameterDescriptor::name);
        ASSERT_NE(serial, block->parameters.end());
        EXPECT_TRUE(serial->runtime_default);
        EXPECT_TRUE(serial->default_value.is_null());
        const auto verify_default = [&](std::string_view name, const gr4cp::domain::BlockParameterDefault& expected_default) {
            const auto setting = std::ranges::find(block->parameters, name, &gr4cp::domain::BlockParameterDescriptor::name);
            ASSERT_NE(setting, block->parameters.end());
            EXPECT_FALSE(setting->runtime_default);
            EXPECT_EQ(setting->default_value, expected_default);
        };
        verify_default("enabled", false);
        verify_default("count", 0);
        verify_default("label", "");
        verify_default("wide", std::to_string(UINT64_MAX));
    };
    verify(declared, "test::Unavailable", std::nullopt);
    const auto ordinary = provider.list();
    EXPECT_EQ(ordinary, declared);
    verify(ordinary, "test::Available", std::nullopt);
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
    ASSERT_EQ(block_it->outputs.size(), 1U);
    EXPECT_EQ(block_it->outputs.front().type, "float32");
    EXPECT_FALSE(block_it->outputs.front().current_port_count);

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

struct RuntimeWidth : gr::Block<RuntimeWidth> {
    std::vector<gr::PortIn<float>> left;
    std::vector<gr::PortOut<float>> right;
    struct Settings {
        gr::Annotated<gr::Size_t, gr::PortCountFor<"left", "right">, gr::RuntimeDefault,
                      gr::Limits<gr::Over<1U>, gr::Max<17U>>> width = 3U;
        GR_MAKE_REFLECTABLE(Settings, width);
    } settings;
    GR_MAKE_REFLECTABLE(RuntimeWidth, left, right, settings);
    gr::work::Status processBulk(auto&&...) { return gr::work::Status::OK; }
};

TEST(Gr4BlockCatalogProviderTest, RuntimeWidthDescribesBothCollectionsWithoutPredictingThePlaceholder) {
    gr::BlockRegistry blocks;
    gr::SchedulerRegistry schedulers;
    ASSERT_TRUE(blocks.insert<RuntimeWidth>("=test::RuntimeWidth"));
    auto loader = std::make_shared<gr::PluginLoader>(blocks, schedulers, std::span<const std::string>{});
    const auto block = gr4cp::catalog::Gr4BlockCatalogProvider(loader).list().at(0);
    const auto width = std::ranges::find(block.parameters, "width", &gr4cp::domain::BlockParameterDescriptor::name);
    ASSERT_NE(width, block.parameters.end());
    EXPECT_TRUE(width->runtime_default);
    EXPECT_TRUE(width->default_value.is_null());
    EXPECT_FALSE(width->observed_value);
    EXPECT_EQ(width->update_policy, "topology");
    EXPECT_EQ(width->minimum_excluded, true);
    for (const auto* port : {&block.inputs.at(0), &block.outputs.at(0)}) {
        EXPECT_EQ(port->size_parameter, "width");
        EXPECT_EQ(port->min_port_count, 2);
        EXPECT_EQ(port->max_port_count, 17);
        EXPECT_FALSE(port->expected_port_count);
        EXPECT_FALSE(port->current_port_count);
    }
}

struct SchemaFixture : gr::Block<SchemaFixture> {
    std::array<gr::PortIn<float>, 0> zero;
    std::array<gr::PortIn<float>, 1> one;
    std::array<gr::PortIn<float>, 3> three;
    std::vector<gr::PortOut<std::uint32_t, gr::Async>> empty;
    gr::PortOut<gr::pmt::Value::Map> records;
    GR_MAKE_REFLECTABLE(SchemaFixture, zero, one, three, empty, records);

    gr::work::Status processBulk(auto&&...) { return gr::work::Status::OK; }
};

TEST(Gr4BlockCatalogProviderTest, DeclaredCollectionsKeepOrderExtentAndElementTypeWithoutObservation) {
    gr::BlockRegistry blocks;
    gr::SchedulerRegistry schedulers;
    ASSERT_TRUE(blocks.insert<SchemaFixture>("=test::Declared"));
    auto loader = std::make_shared<gr::PluginLoader>(blocks, schedulers, std::span<const std::string>{});
    gr4cp::catalog::Gr4BlockCatalogProvider provider(loader);
    const auto block = provider.list().at(0);
    ASSERT_EQ(block.inputs.size(), 3U);
    EXPECT_EQ(block.inputs[0].name, "zero");
    EXPECT_EQ(block.inputs[0].fixed_extent, 0);
    EXPECT_EQ(block.inputs[1].name, "one");
    EXPECT_EQ(block.inputs[1].fixed_extent, 1);
    EXPECT_EQ(block.inputs[2].name, "three");
    EXPECT_EQ(block.inputs[2].fixed_extent, 3);
    ASSERT_EQ(block.outputs.size(), 2U);
    EXPECT_FALSE(block.outputs.back().type.empty());
    EXPECT_EQ(block.outputs.back().type.find("> >"), std::string::npos);
    EXPECT_EQ(block.outputs.front().type, "uint32");
    EXPECT_FALSE(block.outputs.front().fixed_extent);
    EXPECT_FALSE(block.outputs.front().current_port_count);
    EXPECT_FALSE(block.outputs.front().expected_port_count);
    EXPECT_EQ(block.outputs.front().count_source, "unknown");
    EXPECT_EQ(block.outputs.front().is_synchronous, false);

    auto observed = provider.observeDefaultInstance(block.id);
    ASSERT_EQ(observed.inputs.size(), block.inputs.size());
    ASSERT_EQ(observed.outputs.size(), block.outputs.size());
    for (std::size_t i = 0; i < block.inputs.size(); ++i) {
        auto& port = observed.inputs[i];
        EXPECT_EQ(port.current_port_count, block.inputs[i].fixed_extent);
        port.current_port_count.reset();
        EXPECT_EQ(port, block.inputs[i]);
    }
    const auto& output = observed.outputs.front();
    EXPECT_EQ(output.name, block.outputs.front().name);
    EXPECT_EQ(output.type, block.outputs.front().type);
    EXPECT_EQ(output.cardinality_kind, gr4cp::domain::BlockPortCardinalityKind::Dynamic);
    EXPECT_FALSE(output.fixed_extent);
    EXPECT_EQ(output.current_port_count, 0);
    EXPECT_EQ(output.count_source, "snapshot");
    EXPECT_EQ(provider.list().at(0), block);
}

TEST(Gr4BlockCatalogProviderTest, SelectorPredictsZeroWithoutClaimingAnObservation) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());
    const auto catalog = provider.list();
    const auto id = "gr::blocks::basic::Selector<float32>";
    const auto selector = std::ranges::find(catalog, id, &gr4cp::domain::BlockDescriptor::id);
    ASSERT_NE(selector, catalog.end());
    const auto observed = provider.observeDefaultInstance(id);
    const auto check = [](const auto& ports, const auto& actual, const std::string& name) {
        const auto port = std::ranges::find(ports, name, &gr4cp::domain::BlockPortDescriptor::name);
        ASSERT_NE(port, ports.end());
        EXPECT_EQ(port->type, "float32");
        EXPECT_EQ(port->size_parameter, "n_" + name);
        EXPECT_EQ(port->count_source, "setting");
        EXPECT_FALSE(port->min_port_count);
        EXPECT_EQ(port->max_port_count, 32);
        EXPECT_FALSE(port->current_port_count);
        EXPECT_EQ(port->expected_port_count, 0);
        auto copy = actual.at(port - ports.begin());
        EXPECT_EQ(copy.current_port_count, 0);
        copy.current_port_count.reset();
        EXPECT_EQ(copy, *port);
    };
    check(selector->inputs, observed.inputs, "inputs");
    check(selector->outputs, observed.outputs, "outputs");
}

TEST(Gr4BlockCatalogProviderTest, DynamicPortCollectionsExposeCollectionMetadata) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    const auto declared = provider.list();
    const auto add = std::ranges::find(declared, "gr::blocks::math::Add<float32>", &gr4cp::domain::BlockDescriptor::id);
    ASSERT_NE(add, declared.end());
    const auto width = std::ranges::find(add->parameters, "n_inputs", &gr4cp::domain::BlockParameterDescriptor::name);
    ASSERT_NE(width, add->parameters.end());
    EXPECT_EQ(width->update_policy, "topology");
    EXPECT_EQ(width->minimum, gr4cp::domain::BlockParameterConstraint(1));
    EXPECT_EQ(width->maximum, gr4cp::domain::BlockParameterConstraint(32));
    ASSERT_EQ(add->inputs.size(), 1U);
    EXPECT_EQ(add->inputs.front().name, "in");
    EXPECT_EQ(add->inputs.front().type, "float32");
    EXPECT_EQ(add->inputs.front().size_parameter, "n_inputs");
    EXPECT_FALSE(add->inputs.front().current_port_count);
    EXPECT_EQ(add->inputs.front().expected_port_count, 1);
    EXPECT_EQ(add->inputs.front().min_port_count, 1);
    EXPECT_EQ(add->inputs.front().max_port_count, 32);
    ASSERT_EQ(add->outputs.size(), 1U);
    EXPECT_EQ(add->outputs.front().name, "out");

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
    EXPECT_EQ(port_it->min_port_count, 1);
    EXPECT_EQ(port_it->max_port_count, 32);
    EXPECT_EQ(port_it->size_parameter, "n_inputs");
}

}  // namespace

#endif
