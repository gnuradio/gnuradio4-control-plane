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

struct SchemaFixture : gr::Block<SchemaFixture> {
    std::array<gr::PortIn<float>, 0> zero;
    std::array<gr::PortIn<float>, 1> one;
    std::array<gr::PortIn<float>, 3> three;
    gr::MsgPortIn events;
    std::vector<gr::PortOut<std::uint32_t, gr::Async>> empty;
    GR_MAKE_REFLECTABLE(SchemaFixture, zero, one, three, events, empty);

    gr::work::Status processBulk(auto&&...) { return gr::work::Status::OK; }
};

gr::property_map declaration(std::string_view type, std::string_view shape) {
    return {{"type", type}, {"collection_kind", shape}, {"port_kind", "stream"},
            {"is_optional", false}, {"is_synchronous", false}};
}

gr::property_map fixed(std::uint64_t extent) {
    auto entry = declaration("float32", "fixed");
    entry["fixed_extent"] = extent;
    entry["is_synchronous"] = true;
    return entry;
}

gr4cp::domain::BlockDescriptor reflect_fixture(gr::BlockFactory factory, gr::TypeDeclarationAccessor describe = &gr::settings::detail::sharedDeclarationTable<SchemaFixture>) {
    gr::BlockRegistry blocks;
    gr::SchedulerRegistry schedulers;
    blocks.insert("test::Fixture<float32>", "", factory, describe, GR_PLUGIN_CURRENT_ABI_VERSION);
    auto loader = std::make_shared<gr::PluginLoader>(blocks, schedulers, std::span<const std::string>{});
    return gr4cp::catalog::Gr4BlockCatalogProvider(loader).observeDefaultInstance("test::Fixture<float32>");
}

#if defined(GR4CP_TEST_PORT_SCHEMA_V1)

TEST(Gr4PortSchemaIntegrationTest, DeclaredSelectorCollectionsHaveUnknownObservedCounts) {
    const auto catalog = gr4cp::catalog::Gr4BlockCatalogProvider(gr4cp::test::plugin_loader()).listDeclaredTypes();
    const auto selector = std::find_if(catalog.begin(), catalog.end(), [](const auto& block) {
        return block.id == "gr::blocks::basic::Selector<float32>";
    });
    ASSERT_NE(selector, catalog.end());
    for (const auto* ports : {&selector->inputs, &selector->outputs}) {
        const auto collection = std::find_if(ports->begin(), ports->end(), [](const auto& port) {
            return port.collection_kind == "dynamic";
        });
        ASSERT_NE(collection, ports->end());
        EXPECT_EQ(collection->type, "float32");
        EXPECT_EQ(collection->count_source, "setting");
        EXPECT_FALSE(collection->current_port_count.has_value());
        EXPECT_EQ(collection->expected_port_count, 0);
    }
}

TEST(Gr4PortSchemaIntegrationTest, DefaultSelectorHasTypedEmptyCollections) {
    const auto selector = gr4cp::catalog::Gr4BlockCatalogProvider(gr4cp::test::plugin_loader())
                              .observeDefaultInstance("gr::blocks::basic::Selector<float32>");
    const auto check_collection = [](const auto& ports, const char* name, const char* setting) {
        const auto port = std::find_if(ports.begin(), ports.end(), [name](const auto& candidate) {
            return candidate.name == name;
        });
        ASSERT_NE(port, ports.end());
        EXPECT_EQ(port->schema_version, 1);
        EXPECT_EQ(port->type, "float32");
        EXPECT_EQ(port->collection_kind, "dynamic");
        EXPECT_EQ(port->current_port_count, 0);
        EXPECT_EQ(port->count_source, "setting");
        EXPECT_EQ(port->size_parameter, setting);
    };
    check_collection(selector.inputs, "inputs", "n_inputs");
    check_collection(selector.outputs, "outputs", "n_outputs");
}

TEST(Gr4PortSchemaIntegrationTest, RegisteredFixedArraysExposeDeclaredExtentsAndNames) {
    gr::BlockRegistry blocks;
    gr::SchedulerRegistry schedulers;
    ASSERT_TRUE(blocks.insert<SchemaFixture>("=test::Declared"));
    auto loader = std::make_shared<gr::PluginLoader>(blocks, schedulers, std::span<const std::string>{});
    const auto block = gr4cp::catalog::Gr4BlockCatalogProvider(loader).list().at(0);
    ASSERT_EQ(block.outputs.size(), 1U);
    EXPECT_EQ(block.outputs.front().count_source, "unknown");
    EXPECT_FALSE(block.outputs.front().current_port_count);
    EXPECT_FALSE(block.outputs.front().expected_port_count);
    EXPECT_EQ(block.inputs.at(0).fixed_extent, 0);
    ASSERT_GE(block.inputs.size(), 3U);
    for (const auto& [index, extent] : {std::pair{1, 1}, {2, 3}}) {
        const auto& port = block.inputs[index];
        EXPECT_EQ(port.name, index == 1 ? "one" : "three");
        EXPECT_EQ(port.schema_version, 1);
        EXPECT_EQ(port.collection_kind, "fixed");
        EXPECT_EQ(port.type, "float32");
        EXPECT_EQ(port.fixed_extent, extent);
        EXPECT_FALSE(port.current_port_count);
    }
}

#endif

TEST(Gr4BlockCatalogProviderTest, MatchesDeclaredPortsByDirectionAndNameInRuntimeOrder) {
    const auto block = reflect_fixture([](gr::property_map) -> std::unique_ptr<gr::BlockModel> {
        return std::make_unique<gr::BlockWrapper<SchemaFixture>>();
    });
    ASSERT_EQ(block.inputs.size(), 4);
    EXPECT_EQ(block.inputs[0].name, "zero");
    EXPECT_EQ(block.inputs[1].name, "one");
    EXPECT_EQ(block.inputs[2].name, "three");
    for (const auto& [index, extent] : {std::pair{0, 0}, {1, 1}, {2, 3}}) {
        const auto& port = block.inputs[index];
        EXPECT_EQ(port.schema_version, 1);
        EXPECT_EQ(port.collection_kind, "fixed");
        EXPECT_EQ(port.fixed_extent, extent);
        EXPECT_EQ(port.cardinality_kind, gr4cp::domain::BlockPortCardinalityKind::Fixed);
        EXPECT_EQ(port.type, "float32");
        EXPECT_EQ(port.current_port_count, extent);
        EXPECT_EQ(port.min_port_count, extent);
        EXPECT_EQ(port.max_port_count, extent);
        EXPECT_FALSE(port.count_source);
        EXPECT_FALSE(port.size_parameter);
    }
    const auto& events = block.inputs.back();
    EXPECT_EQ(events.collection_kind, "single");
    EXPECT_EQ(events.port_kind, "message");
    EXPECT_EQ(events.is_synchronous, true);
    EXPECT_FALSE(events.fixed_extent);
    const auto& empty = block.outputs.at(0);
    EXPECT_EQ(empty.type, "uint32");
    EXPECT_EQ(empty.collection_kind, "dynamic");
    EXPECT_EQ(empty.count_source, "snapshot");
    EXPECT_EQ(empty.is_optional, false);
    EXPECT_EQ(empty.is_synchronous, false);
    EXPECT_FALSE(empty.fixed_extent);
}

TEST(Gr4BlockCatalogProviderTest, MissingOrUnsupportedSchemaNeverGuessesAnEmptyTypeFromTheId) {
    const auto absent = reflect_fixture([](gr::property_map) -> std::unique_ptr<gr::BlockModel> {
        return std::make_unique<gr::BlockWrapper<SchemaFixture>>();
    }, []() -> const std::shared_ptr<const gr::settings::detail::DeclarationTable>& {
        static const auto table = std::make_shared<const gr::settings::detail::DeclarationTable>(
            gr::settings::detail::DeclarationTable{.blockType = "test::Fixture<float32>"});
        return table;
    });
    const auto future = reflect_fixture([](gr::property_map) -> std::unique_ptr<gr::BlockModel> {
        return std::make_unique<gr::BlockWrapper<SchemaFixture>>();
    }, []() -> const std::shared_ptr<const gr::settings::detail::DeclarationTable>& {
        static const auto table = [] {
        gr::settings::detail::DeclarationTable instance{.blockType = "test::Fixture<float32>"};
        instance.metadata["gr:port_schema"] = gr::property_map{
            {"version", std::uint32_t{2}}, {"inputs", gr::property_map{{"one", fixed(1)}}},
            {"outputs", gr::property_map{{"empty", declaration("uint32", "dynamic")}}},
        };
        return std::make_shared<const gr::settings::detail::DeclarationTable>(std::move(instance));
        }();
        return table;
    });
    EXPECT_EQ(absent, future);
    EXPECT_TRUE(absent.outputs.at(0).type.empty());
    EXPECT_FALSE(absent.outputs.at(0).is_optional.has_value());
    EXPECT_FALSE(absent.inputs.at(0).schema_version);
    EXPECT_EQ(absent.inputs.at(1).type, "float32");
    EXPECT_EQ(absent.inputs.at(1).count_source, "snapshot");
    EXPECT_EQ(absent.inputs.at(3).port_kind, "message");
}

TEST(Gr4BlockCatalogProviderTest, RejectsMalformedAndContradictoryEntriesIndependently) {
    const auto block = reflect_fixture([](gr::property_map) -> std::unique_ptr<gr::BlockModel> {
        return std::make_unique<gr::BlockWrapper<SchemaFixture>>();
    }, []() -> const std::shared_ptr<const gr::settings::detail::DeclarationTable>& {
        static const auto table = [] {
        gr::settings::detail::DeclarationTable instance{.blockType = "test::Fixture<float32>"};
        auto broken = declaration("uint32", "dynamic");
        broken["is_optional"] = "false";
        instance.metadata["gr:port_schema"] = gr::property_map{
            {"version", std::uint32_t{1}},
            {"inputs", gr::property_map{{"zero", fixed(UINT64_MAX)}, {"one", fixed(3)}, {"three", fixed(3)},
                                        {"empty", declaration("float32", "dynamic")}}},
            {"outputs", gr::property_map{{"empty", broken}, {"Empty", declaration("float32", "dynamic")}}},
        };
        return std::make_shared<const gr::settings::detail::DeclarationTable>(std::move(instance));
        }();
        return table;
    });
    EXPECT_FALSE(block.inputs.at(0).schema_version);
    EXPECT_FALSE(block.inputs.at(1).fixed_extent);
    EXPECT_EQ(block.inputs.at(1).current_port_count, 1);
    EXPECT_EQ(block.inputs.at(2).fixed_extent, 3);
    EXPECT_FALSE(block.outputs.at(0).schema_version);
    EXPECT_TRUE(block.outputs.at(0).type.empty());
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

TEST(Gr4BlockCatalogProviderTest, RuntimePortCountPreservesTheLinkWithoutPredictingASize) {
    const gr::property_map meta{{"width::type", "int32"}, {"width::port_count_for", "streams"},
                                {"width::runtime_default", true}, {"width::default", 0}};
    gr4cp::domain::BlockDescriptor block;
    block.inputs = {collection("streams", 3)};
    block.parameters = gr4cp::catalog::detail::describe_parameters({}, {}, meta, false);
    ASSERT_EQ(block.parameters.size(), 1U);
    EXPECT_TRUE(block.parameters.front().default_value.is_null());
    gr4cp::catalog::detail::resolve_collection_counts(block, meta);
    EXPECT_EQ(block.inputs.front().size_parameter, "width");
    EXPECT_FALSE(block.inputs.front().expected_port_count);
    EXPECT_EQ(block.inputs.front().current_port_count, 3);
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

using Constraint = gr4cp::domain::BlockParameterConstraint;

TEST(Gr4BlockCatalogProviderTest, CatalogDefaultsUseLiveSettingValueShapes) {
    const auto parameters = gr4cp::catalog::detail::describe_parameters(
        {{"bins", std::vector<std::uint32_t>{0, UINT32_MAX}}, {"count", UINT64_MAX},
         {"offset", std::complex<float>(1.f, -2.f)}, {"options", gr::property_map{{"enabled", true}}}}, {}, {});
    ASSERT_EQ(parameters.size(), 4U);
    EXPECT_EQ(parameters[0].default_value, nlohmann::json::array({0, UINT32_MAX}));
    EXPECT_EQ(parameters[1].default_value, std::to_string(UINT64_MAX));
    EXPECT_EQ(parameters[2].default_value, (nlohmann::json{{"real", 1.0}, {"imag", -2.0}}));
    EXPECT_EQ(parameters[3].default_value, (nlohmann::json{{"enabled", true}}));
}

TEST(Gr4BlockCatalogProviderTest, PackBitsDerivesItsInputChunkDuringSetup) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());
    const auto catalog = provider.list();
    const auto pack = std::ranges::find(catalog, "gr::blocks::math::PackBits", &gr4cp::domain::BlockDescriptor::id);
    if (pack == catalog.end()) GTEST_SKIP() << "PackBits is not installed";
    const auto check = [](const auto& block, int expected) {
        const auto input = std::ranges::find(block.parameters, "input_chunk_size", &gr4cp::domain::BlockParameterDescriptor::name);
        ASSERT_NE(input, block.parameters.end());
        EXPECT_EQ(input->default_value, expected);
    };
    check(*pack, 1);
    check(provider.observeDefaultInstance(pack->id), 8);
    check(*pack, 1);
}

TEST(Gr4BlockCatalogProviderTest, DeclaredDefaultsKeepTypedValuesAndAccessWithoutObservation) {
    const gr::property_map meta{
        {"bins::type", "uint32_vector"}, {"bins::default", std::vector<std::uint32_t>{}},
        {"count::type", "uint64"}, {"count::default", UINT64_MAX}, {"count::access", "read_only"},
        {"device::type", "float64"},
        {"enabled::type", "bool"}, {"enabled::default", false},
        {"label::type", "str"}, {"label::default", ""},
        {"offset::type", "complex32"}, {"offset::default", std::complex<float>(1.f, -2.f)},
        {"options::type", "map"}, {"options::default", gr::property_map{}},
        {"width::type", "int32"}, {"width::default", 0}, {"width::one_of", std::vector<int>{1, 3}},
        {"width::port_count_for", "streams"},
    };
    gr4cp::domain::BlockDescriptor block;
    block.parameters = gr4cp::catalog::detail::describe_parameters({}, {}, meta, false);
    const auto& parameters = block.parameters;
    ASSERT_EQ(parameters.size(), 8U);
    EXPECT_EQ(parameters[0].default_value, nlohmann::json::array());
    EXPECT_EQ(parameters[1].default_value, std::to_string(UINT64_MAX));
    EXPECT_EQ(parameters[1].runtime_mutability, "read_only");
    EXPECT_TRUE(parameters[2].default_value.is_null());
    EXPECT_EQ(parameters[3].default_value, false);
    EXPECT_EQ(parameters[4].default_value, "");
    EXPECT_EQ(parameters[5].default_value, (nlohmann::json{{"real", 1.0}, {"imag", -2.0}}));
    EXPECT_EQ(parameters[6].default_value, nlohmann::json::object());
    EXPECT_EQ(parameters[7].default_value, 0);
    block.inputs = {collection("streams", 1)};
    gr4cp::catalog::detail::resolve_collection_counts(block, meta);
    EXPECT_FALSE(block.inputs.front().expected_port_count);
    EXPECT_EQ(block.inputs.front().current_port_count, 1);
}

TEST(Gr4BlockCatalogProviderTest, DeclaredAndWritableKeysNeedNoHeldDefault) {
    const auto parameters = gr4cp::catalog::detail::describe_parameters(
        {{"fixed", false}, {"name", "block"}}, {"fixed", "name", "unreported"},
        {{"fixed::access", "read_only"}, {"status::type", "uint64"}, {"status::access", "read_only"},
         {"status::documentation", "Samples"}, {"unreported::update_policy", "stopped"}});
    ASSERT_EQ(parameters.size(), 4U);
    EXPECT_EQ(parameters[0].runtime_mutability, "read_only");
    EXPECT_EQ(parameters[0].default_value, false);
    EXPECT_EQ(parameters[1].runtime_mutability, "immutable");
    EXPECT_EQ(parameters[2].name, "status");
    EXPECT_EQ(parameters[2].declared_type, "uint64");
    EXPECT_EQ(parameters[2].type, "int");
    EXPECT_EQ(parameters[2].summary, "Samples");
    EXPECT_EQ(parameters[2].runtime_mutability, "read_only");
    EXPECT_TRUE(parameters[2].default_value.is_null());
    EXPECT_FALSE(parameters[2].update_policy);
    EXPECT_EQ(parameters[3].name, "unreported");
    EXPECT_EQ(parameters[3].update_policy, "stopped");
    EXPECT_FALSE(parameters[3].runtime_mutability);
}

TEST(Gr4BlockCatalogProviderTest, PreservesTypedChoicesBoundsAndEnumSubsets) {
    const auto parameters = gr4cp::catalog::detail::describe_parameters({}, {"gain", "mode", "width", "wide"}, {
        {"gain::type", "float32"}, {"gain::unit", "dB"},
        {"gain::minimum", 0.0F}, {"gain::minimum_excluded", true}, {"gain::limits", "over 0"},
        {"mode::enum_values", std::vector<std::string>{"A", "B", "C"}}, {"mode::enum_type", "Mode"},
        {"mode::one_of", gr::Tensor<gr::pmt::Value>{gr::pmt::Value("A"), gr::pmt::Value("C")}},
        {"wide::maximum", UINT64_MAX}, {"wide::maximum_excluded", false},
        {"width::minimum", 0}, {"width::minimum_excluded", false},
        {"width::maximum", 0}, {"width::maximum_excluded", false},
        {"width::one_of", std::vector<int>{0, 2, 8}}, {"width::update_policy", "topology"}});
    ASSERT_EQ(parameters.size(), 4U);
    const auto& gain = parameters[0];
    EXPECT_EQ(gain.minimum, Constraint(0.0));
    EXPECT_EQ(gain.minimum_excluded, true);
    EXPECT_FALSE(gain.maximum);
    EXPECT_FALSE(gain.maximum_excluded);
    EXPECT_EQ(gain.limits, "over 0");
    EXPECT_EQ(gain.unit, "dB");
    EXPECT_EQ(parameters[1].enum_type, "Mode");
    EXPECT_EQ(parameters[1].enum_choices, (std::vector<std::string>{"A", "B", "C"}));
    EXPECT_EQ(parameters[1].one_of, (std::vector<Constraint>{"A", "C"}));
    EXPECT_EQ(parameters[2].maximum, Constraint(std::to_string(UINT64_MAX)));
    EXPECT_FALSE(parameters[2].minimum);
    const auto& width = parameters[3];
    EXPECT_EQ(width.minimum, Constraint(0));
    EXPECT_EQ(width.maximum, width.minimum);
    EXPECT_EQ(width.maximum_excluded, false);
    EXPECT_EQ(width.minimum_excluded, false);
    EXPECT_EQ(width.one_of, (std::vector<Constraint>{0, 2, 8}));
    EXPECT_EQ(width.update_policy, "topology");
    EXPECT_FALSE(width.runtime_mutability);
}

TEST(Gr4BlockCatalogProviderTest, DynamicPortCollectionsExposeCollectionMetadata) {
    gr4cp::catalog::Gr4BlockCatalogProvider provider(gr4cp::test::plugin_loader());

    std::vector<gr4cp::domain::BlockDescriptor> blocks;
    try {
        blocks = provider.list();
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
    EXPECT_FALSE(port_it->current_port_count);
    EXPECT_EQ(port_it->expected_port_count, 1);
    EXPECT_EQ(port_it->count_source, "setting");
    EXPECT_EQ(port_it->min_port_count, 1);
    EXPECT_EQ(port_it->max_port_count, 32);
    EXPECT_EQ(port_it->size_parameter, "n_inputs");
    const auto count = std::ranges::find(block_it->parameters, "n_inputs", &gr4cp::domain::BlockParameterDescriptor::name);
    ASSERT_NE(count, block_it->parameters.end());
    EXPECT_EQ(count->update_policy, "topology");
    EXPECT_FALSE(count->runtime_mutability);
    EXPECT_EQ(count->minimum, Constraint(1));
    EXPECT_EQ(count->maximum, Constraint(32));
    EXPECT_EQ(count->minimum_excluded, false);
    EXPECT_EQ(count->maximum_excluded, false);
}

}  // namespace

#endif
