import importlib.util
import math
import re
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch


REPO_ROOT = Path(__file__).parents[1]
GENERATOR_PATH = REPO_ROOT / "cmake" / "generate_scene_settings_catalog.py"
SPEC = importlib.util.spec_from_file_location("scene_catalog_generator", GENERATOR_PATH)
GENERATOR = importlib.util.module_from_spec(SPEC)
assert SPEC.loader
SPEC.loader.exec_module(GENERATOR)


def _cmake_catalog_floors():
    """The floors CMake passes the generator, so the gate cannot drift from what CI runs."""
    cmake = (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    return tuple(
        int(re.search(rf"--{flag}\s+(\d+)", cmake).group(1))
        for flag in ("min-entries", "min-controllable", "min-controllable-features"))


CMAKE_CATALOG_FLOORS = _cmake_catalog_floors()
CONTROLLABLE_FLAG = "SceneSettingsCatalog::SettingFlag::SceneControllable"


def make_control_binding(owner, path, label, control_kind):
    return GENERATOR.ControlBinding(
        owner,
        tuple(path),
        GENERATOR.LocalizedText(label),
        GENERATOR.LocalizedText(),
        control_kind)


def make_control_index(*bindings):
    return GENERATOR.ControlIndex(
        {(binding.owner, binding.path): binding for binding in bindings},
        {}, {}, {}, set())


class SceneSettingsCatalogGeneratorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.entries = GENERATOR.build_entries(Path(__file__).parents[1])
        cls.entries_by_id = {
            (entry["feature"], entry["path"], entry["key"]): entry
            for entry in cls.entries
        }

    def test_shared_llf_settings_remain_addressable(self):
        for key in (
            "EnableParticleLights", "EnableParticleLightsCulling",
            "EnableParticleLightsDetection", "EnableParticleLightsOptimization",
            "ParticleLightsSaturation", "ParticleBrightness", "ParticleRadius",
            "BillboardBrightness", "BillboardRadius", "ParticleClusterThreshold",
            "MaxParticlesPerEmitter", "MaxParticleDistance",
            "JsonPlacedLightIntensity", "JsonPlacedLightsInteriorsOnly",
            "JsonPlacedLightsPortalStrictOnly",
        ):
            with self.subTest(key=key):
                entry = self.entries_by_id[("LightLimitFix", "", key)]
                self.assertEqual(entry["access"], f"settings.{key}")
                self.assertTrue(entry["addressable"])

    def test_static_visibility_toggles_have_an_exact_ui_only_contract(self):
        source = r'''
#define I18N_KEY_PREFIX "feature.example."
void Example::DrawSettings() {
    static bool expanded;
    ImGui::Checkbox(T(TKEY("expanded"), "More##Expanded"), &expanded);
    if (expanded) { DrawDetails(); }
    if (runtime::visible && expanded) { DrawAnotherSection(); }
    DrawExtra();
}
void Example::DrawExtra() {
    static bool details = false;
    ImGui::Checkbox("Details", &details);
    if (details) { DrawDetails(); }
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            controls = GENERATOR.collect_ui_controls([path], {"Example": {"short": "Example"}})
            output = Path(directory) / "generated"
            GENERATOR.write_catalog([], output, controls)
            generated = (output / "SceneSettingsCatalog.generated.cpp").read_text(encoding="utf-8")
        self.assertEqual(len(controls), 2)
        self.assertTrue(all(control["uiOnly"] for control in controls))
        translated = next(control for control in controls if control["labelKey"])
        self.assertEqual(translated["labelKey"], "feature.example.expanded")
        self.assertEqual(translated["label"], "More##Expanded")
        self.assertIn('"More##Expanded", "feature.example.expanded", true', generated)

    def test_ui_only_contract_rejects_writeback_address_escape_and_ambiguity(self):
        cases = {
            "persisted writeback": "settings.enabled = expanded;",
            "address escape": "Consume(&expanded);",
            "alias": "bool& alias = expanded;",
            "modified condition": "if (expanded = true) { DrawDetails(); }",
            "second control": 'ImGui::Checkbox("Another", &expanded);',
            "duplicate label": 'static bool other; ImGui::Checkbox("More", &other); if (other) { DrawDetails(); }',
            "dynamic label": 'bool other; ImGui::Checkbox(RuntimeLabel(), &other);',
        }
        for name, extra in cases.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "Example.cpp"
                path.write_text('''void Example::DrawSettings() {
                    static bool expanded;
                    ImGui::Checkbox("More", &expanded);
                    if (expanded) { DrawDetails(); }
                ''' + extra + "}", encoding="utf-8")
                controls = GENERATOR.collect_ui_controls([path], {"Example": {"short": "Example"}})
                self.assertFalse(any(control["uiOnly"] for control in controls))

    def test_stack_temporaries_are_not_ui_only_visibility_controls(self):
        source = '''void Example::DrawSettings() {
            bool displayed = settings.enabled && available;
            if (ImGui::Checkbox("Enabled", &displayed))
                settings.enabled = displayed;
        }'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            controls = GENERATOR.collect_ui_controls([path], {"Example": {"short": "Example"}})
        self.assertEqual(len(controls), 1)
        self.assertFalse(controls[0]["uiOnly"])

    def test_static_checkbox_handlers_are_not_ui_only_visibility_controls(self):
        source = '''void Example::DrawSettings() {
            static bool expanded;
            if (ImGui::Checkbox("More", &expanded))
                settings.enabled = true;
            if (expanded) { DrawDetails(); }
        }'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            controls = GENERATOR.collect_ui_controls([path], {"Example": {"short": "Example"}})
        self.assertEqual(len(controls), 1)
        self.assertFalse(controls[0]["uiOnly"])

    def test_inline_comment_does_not_hide_following_field(self):
        fields = GENERATOR.parse_struct_fields(
            "uint mode = 0; // explanation; (with parentheses)\n"
            "bool enabled = Runtime::IsEnabled() ? true : false;")
        self.assertEqual(fields["mode"], "uint")
        self.assertEqual(fields["enabled"], "bool")

    def test_versioned_json_initializer_discovers_only_direct_members(self):
        source = '''
        void to_json(nlohmann::json& j, const MapSettings& value)
        {
            j = { { "version", 2 }, { "type", value.type }, { "layers", value.layers } };
        }
        void to_json(nlohmann::json& j, const Renamed& value)
        {
            j = { { "other", value.field } };
        }
        void Example::SaveSettings(json& output)
        {
            auto profile = BuildProfile();
            output = { { "gain", settings.gain }, { "profile", profile } };
        }
        void to_json(nlohmann::json& j, const Transformed& value)
        {
            j = { { "amount", value.amount * 2 } };
        }
        void to_json(nlohmann::json& j, const Conditional& value)
        {
            if (value.enabled) j = { { "amount", value.amount } };
        }
        // void to_json(nlohmann::json& j, const Commented& value) { j = { { "x", value.x } }; }
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Settings.cpp"
            path.write_text(source, encoding="utf-8")
            schemas = GENERATOR.collect_json_initializer_fields([path])
        self.assertEqual(schemas, {
            "MapSettings": {"type": "type", "layers": "layers"},
            "Renamed": {"field": "other"},
            "Example::Settings": {"gain": "gain"},
        })

    def test_parameter_origins_accept_only_constant_array_indices(self):
        parameters = (("Settings", "value", None),)
        self.assertEqual(
            GENERATOR.find_parameter_origin("&value.layers[ 1 ].range.z", parameters),
            (0, ("layers", "1", "range", "z")))
        for expression in ("value.layers[index]", "value.layers[1 + 1]", "value.amount * 2"):
            self.assertIsNone(GENERATOR.find_parameter_origin(expression, parameters))

    def test_physical_sky_distribution_ranges_bind_both_intervals(self):
        roots = [
            (f"cloudMap/procedural/parameters/{layer}/range", -16.0, 16.0, -16.0, 16.0)
            for layer in ("primary", "secondary", "coverageGain", "modeling", "modelingGain", "heightVariation")
        ]
        for path, input_min, input_max, output_min, output_max in roots:
            for component, key in enumerate("xyzw"):
                with self.subTest(path=path, component=key):
                    entry = self.entries_by_id[("PhysicalSky", path, key)]
                    self.assertEqual(entry["sourceWidget"], "DragFloat2")
                    self.assertIn("SceneControllable", entry["flags"])
                    self.assertIn("Transitionable", entry["flags"])
                    self.assertEqual(entry["serializedPath"], path.rsplit("/", 1)[0])
                    self.assertEqual(entry["serializedKey"], "range")
                    self.assertEqual(entry["serializedComponent"], component)
                    self.assertEqual(entry["aggregateStart"], 0 if component < 2 else 2)
                    self.assertEqual(entry["aggregateCount"], 2)
                    self.assertEqual((entry["minimum"], entry["maximum"]),
                                     (input_min, input_max) if component < 2 else (output_min, output_max))

    def test_local_cloud_is_one_blendable_scene_value(self):
        entry = self.entries_by_id[("PhysicalSky", "cloudMap", "localCloud")]
        self.assertEqual(entry["type"], "Blend")
        self.assertEqual(entry["editorSemantic"], "Blend")
        self.assertEqual(entry["serializedPath"], "cloudMap")
        self.assertEqual(entry["serializedKey"], "localCloud")
        self.assertEqual(entry["access"], "settings.cloudMap.localCloud")
        for flag in ("Persisted", "SceneControllable", "Transitionable"):
            self.assertIn(flag, entry["flags"])
        self.assertTrue(entry["displayNameKey"])
        self.assertFalse(any(item["feature"] == "PhysicalSky" and
                             item["path"].startswith("cloudMap/localCloud/") for item in self.entries))

    def test_supercell_storm_selection_is_transitionable(self):
        entry = self.entries_by_id[("PhysicalSky", "", "supercellStorms")]
        self.assertEqual(entry["type"], "Blend")
        self.assertEqual(entry["editorSemantic"], "Blend")
        self.assertEqual(entry["serializedKey"], "supercellStorms")
        for flag in ("Persisted", "SceneControllable", "Transitionable"):
            self.assertIn(flag, entry["flags"])

    def test_physical_sky_weather_shape_binds_authoring_fields(self):
        fields = {
            "bottomSpreadScale": "cloud_bottom_spread_scale",
            "bottomSpreadHeight": "cloud_bottom_spread_height",
            "bottomSoftness": "cloud_bottom_softness",
            "bottomSoftnessHeight": "cloud_bottom_softness_height",
            "topExpansionScale": "cloud_top_expansion",
            "densityScale": "cloud_density_scale",
        }
        for key, label in fields.items():
            with self.subTest(setting=key):
                entry = self.entries_by_id[("PhysicalSky", "cloudLayer/low", key)]
                self.assertEqual(entry["type"], "Float")
                for flag in ("Persisted", "Transitionable", "SceneControllable"):
                    self.assertIn(flag, entry["flags"])
                self.assertEqual(entry["serializedPath"], "cloudLayer/low")
                self.assertEqual(entry["serializedKey"], key)
                self.assertEqual(entry["serializedComponent"], -1)
                self.assertEqual(entry["access"], f"settings.cloudLayer.low.{key}")
                self.assertTrue(entry["addressable"])
                self.assertEqual(entry["sourceWidget"], "SliderFloat")
                self.assertEqual(entry["numericTransform"], "Identity")
                self.assertEqual(entry["displayNameKey"], f"feature.physical_sky.{label}")
                self.assertIn("feature.physical_sky.composition", entry["displayPathKeys"])
                self.assertEqual((entry["minimum"], entry["maximum"]),
                                 (0.001 if key == "bottomSpreadHeight" else 0.0, 1.0))
        for key in ("coverageBottomPower", "coverageHeightRange", "bottomDensityPower",
                    "bottomDensityWidth", "topExpansion", "lowDensityScale"):
            self.assertNotIn(("PhysicalSky", "cloudLayer/low", key), self.entries_by_id)

    def test_multiline_and_cast_initializers_preserve_field_types(self):
        fields = GENERATOR.parse_struct_fields("""
            uint mode = (uint)Mode::Default;
            std::vector<int> values = {
                MakeValue(1),
                MakeValue(2)
            };
        """)
        self.assertEqual(fields["mode"], "uint")
        self.assertEqual(fields["values"], "std::vector<int>")

    def test_feature_matching_is_exact_and_inherited_fields_are_merged(self):
        feature_source = """
        struct RootFeature : Feature {
            struct PerFrame { float strength = 1.0f; };
            struct Settings : PerFrame { bool enabled = true; } settings;
        };
        """
        prefixed_source = """
        struct PrefixedRootFeature {
            struct Settings { float wrong = 0.0f; } settings;
        };
        """
        with tempfile.TemporaryDirectory() as directory:
            feature_path = Path(directory) / "RootFeature.h"
            prefixed_path = Path(directory) / "PrefixedRootFeature.h"
            feature_path.write_text(feature_source, encoding="utf-8")
            prefixed_path.write_text(prefixed_source, encoding="utf-8")
            features = {"RootFeature": {"short": "RootFeature", "name": "RootFeature", "source": str(feature_path)}}
            paths = [feature_path, prefixed_path]
            fields = GENERATOR.collect_feature_struct_fields(paths, features)
            members = GENERATOR.collect_feature_member_fields(paths, features)
        self.assertEqual(fields["RootFeature"]["Settings"], {
            "strength": "float",
            "enabled": "bool",
        })
        self.assertEqual(members["RootFeature"]["settings"], "Settings")

    def test_globally_qualified_local_base_resolves_inherited_fields(self):
        source = """
        struct RootFeature : Feature {
            struct PerFrame { float strength = 1.0f; };
            struct Settings : ::RootFeature::PerFrame { bool enabled = true; } settings;
        };
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "RootFeature.h"
            path.write_text(source, encoding="utf-8")
            features = {"RootFeature": {"short": "RootFeature", "name": "RootFeature", "source": str(path)}}
            fields = GENERATOR.collect_feature_struct_fields([path], features, {})
        self.assertEqual(fields["RootFeature"]["Settings"], {"strength": "float", "enabled": "bool"})

    def test_casts_inside_template_arguments_do_not_hide_data_members(self):
        fields = GENERATOR.parse_top_level_fields('''
            std::array<std::shared_ptr<Component>, static_cast<size_t>(Slot::Count)> components;
            std::function<void(float)> callback;
            std::array<float, 4> GetValues() const;
            void (*functionPointer)(float);
        ''')
        self.assertEqual(fields, {
            "components": "std::array<std::shared_ptr<Component>, static_cast<size_t>(Slot::Count)>",
            "callback": "std::function<void(float)>",
        })

    def test_public_member_addresses_follow_inheritance_and_name_hiding(self):
        source = '''
        struct Base {
            bool enabled = true;
            float hidden = 1.0f;
        protected:
            float protectedValue = 1.0f;
        private:
            float privateValue = 1.0f;
        };
        struct Other { bool enabled = true; };
        struct Component : public Base {
            float amount = 1.0f;
        private:
            float hidden = 2.0f;
        };
        class PrivateComponent : Base { public: float amount = 1.0f; };
        struct Ambiguous : Base, Other {};
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Components.h"
            path.write_text(source, encoding="utf-8")
            members = GENERATOR.collect_feature_member_fields(
                [path], {name: {} for name in ("Component", "PrivateComponent", "Ambiguous")},
                public_only=True)
        self.assertEqual(members["Component"], {"enabled": "bool", "amount": "float"})
        self.assertEqual(members["PrivateComponent"], {"amount": "float"})
        self.assertNotIn("enabled", members["Ambiguous"])

    def test_feature_type_aliases_resolve_to_their_underlying_struct(self):
        source = """
        struct AliasFeature : Feature {
            struct RealType { float value = 0.0f; };
            using AliasedType = RealType;
            struct Settings { AliasedType aliased{}; } settings;
            std::string GetShortName() { return "Alias"; }
            std::string GetName() { return "Alias Feature"; }
        };
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "AliasFeature.h"
            path.write_text(source, encoding="utf-8")
            features = GENERATOR.collect_features([path])
            aliases = GENERATOR.collect_feature_type_aliases([path], features)
        self.assertEqual(aliases["AliasFeature"]["AliasedType"], "RealType")

    def test_feature_names_resolve_constants_wrappers_and_helpers(self):
        source = """
        struct Example : Feature {
            static constexpr std::string_view kShortName = "Example";
            static constexpr auto kDisplayName = "Example Feature";
            static std::string_view NameValue() { return kDisplayName; }
            std::string GetShortName() override { return std::string(kShortName); }
            std::string GetName() override { return std::string(NameValue()); }
        };
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.h"
            path.write_text(source, encoding="utf-8")
            features = GENERATOR.collect_features([path])
        self.assertEqual(features["Example"]["short"], "Example")
        self.assertEqual(features["Example"]["name"], "Example Feature")

    def test_doc_comment_naming_a_class_does_not_hide_the_feature(self):
        source = """
        /** @brief Feature class for the demo effect. */
        struct Demo : Feature {
            std::string GetShortName() override { return "Demo"; }
        };
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Demo.h"
            path.write_text(source, encoding="utf-8")
            features = GENERATOR.collect_features([path])
        self.assertEqual(list(features), ["Demo"])

    def test_masking_skips_digit_separators_and_raw_strings(self):
        source = 'int a = 1\'000; auto s = R"x(a "quoted" \\ value)x"; bool b = true;'
        masked = GENERATOR.mask_cpp_source(source)
        self.assertEqual(len(masked), len(source))
        self.assertIn("int a = 1'000;", masked)
        self.assertIn("bool b = true;", masked)
        self.assertNotIn("quoted", masked)

    def test_split_args_ignores_comparison_and_arrow_angles(self):
        self.assertEqual(
            GENERATOR.split_args("a < b, c->d, std::map<int, float> e"),
            ["a < b", "c->d", "std::map<int, float> e"])

    def test_save_root_is_the_json_parameter_assignment(self):
        source = """
        void Demo::SaveSettings(json& o_json)
        {
            const bool wasEnabled = enabled;
            o_json = settings;
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Demo.cpp"
            path.write_text(source, encoding="utf-8")
            roots = GENERATOR.collect_save_roots([path])
        self.assertEqual(roots["Demo"], "settings")

    def test_catalog_validation_rejects_too_few_entries(self):
        with self.assertRaises(ValueError):
            GENERATOR.validate_entries([], 1)
        with self.assertRaises(ValueError):
            GENERATOR.validate_entries([{"feature": "One"}], 2)

    def test_i18n_keys_include_file_prefix(self):
        translated = GENERATOR.extract_i18n_call(
            'ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.strength)',
            "feature.example.")
        self.assertEqual(translated, ("feature.example.strength", "Strength"))

    def test_ui_labels_support_named_settings_objects(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &bendSettings.Strength, 0.0f, 1.0f);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        binding = index.bindings[("Example", ("Strength",))]
        self.assertEqual(binding.label, GENERATOR.LocalizedText(
            "Strength", "feature.example.strength"))
        self.assertEqual(binding.category, GENERATOR.LocalizedText())
        self.assertEqual(
            (binding.control_kind, binding.minimum, binding.maximum,
             binding.display_scale),
            ("SliderFloat", 0.0, 1.0, 1.0))

    def test_feature_owned_ui_helpers_discover_direct_controls(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            DrawPanel();
        }
        void Example::DrawPanel()
        {
            ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.enabled);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])

        binding = index.bindings[("Example", ("enabled",))]
        self.assertEqual(binding.control_kind, "Checkbox")
        self.assertEqual(binding.label, GENERATOR.LocalizedText(
            "Enabled", "feature.example.enabled"))

    def test_diagnostic_text_does_not_replace_control_label(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, 1.0f);
            ImGui::Text(T(TKEY("strength_debug"), "Strength: %.2f"), settings.Strength);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        binding = index.bindings[("Example", ("Strength",))]
        self.assertEqual(binding.label, GENERATOR.LocalizedText(
            "Strength", "feature.example.strength"))
        self.assertEqual(binding.control_kind, "SliderFloat")

    def test_reachable_draw_methods_project_scalar_helpers(self):
        source = r'''
        #define I18N_KEY_PREFIX "feature.example."
        void DrawAmount(const char* label, float& value, float maximum = 4.f)
        {
            ImGui::SliderFloat(label, &value, 0.f, maximum);
        }
        void Example::DrawSettings() { DrawDetails(); }
        void Example::DrawDetails()
        {
            DrawAmount(T(TKEY("amount"), "Amount"), settings.amount);
        }
        void Example::Unused()
        {
            DrawAmount("Unused", settings.unused);
        }
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        amount = index.bindings[("Example", ("amount",))]
        self.assertEqual(amount.label, GENERATOR.LocalizedText(
            "Amount", "feature.example.amount"))
        self.assertEqual((amount.minimum, amount.maximum), (0.0, 4.0))
        self.assertNotIn(("Example", ("unused",)), index.bindings)

    def test_selector_paths_include_tabs_from_draw_helpers(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            DrawPageSettings();
        }
        void Example::DrawPageSettings()
        {
            if (ImGui::BeginTabItem(T(TKEY("page"), "Page"))) {
                DrawNestedSettings(settings.Nested);
                ImGui::EndTabItem();
            }
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            roots = GENERATOR.collect_tab_selector_roots([path])
        self.assertEqual(
            roots[("Example", ("Nested",))],
            (("Page",), ("feature.example.page",)))

    def test_catalog_paths_escape_display_separators(self):
        self.assertEqual(
            GENERATOR.join_catalog_path(("Group/Heading", "Value~Name")),
            "Group~1Heading/Value~0Name")

    def test_indexed_control_paths_match_concrete_array_elements(self):
        self.assertEqual(
            GENERATOR.normalize_setting_path("Ghosts[i].Color.data()"),
            ("Ghosts", "*", "Color"))
        color = make_control_binding(
            "Example", ("Ghosts", "*", "Color"), "Color", "ColorEdit3")
        match = make_control_index(color).match(
            ("Example",), ("Ghosts", "3", "Color"))
        self.assertIsNotNone(match)
        self.assertEqual(match.binding, color)

    def test_vector_controls_preserve_control_slices(self):
        index = make_control_index(
            make_control_binding("Example", ("mixed", "x"), "Color", "ColorEdit3"),
            make_control_binding("Example", ("mixed", "w"), "Distance", "SliderFloat"),
            make_control_binding("Example", ("split", "x"), "First Pair", "InputFloat2"),
            make_control_binding("Example", ("split", "z"), "Second Pair", "InputFloat2"))
        components = ("x", "y", "z", "w")

        mixed = [
            GENERATOR.resolve_vector_binding(
                index, ("Example",), ("mixed",), components, component)[1:]
            for component in range(4)
        ]
        self.assertEqual(mixed, [
            (0, 3, "Color"),
            (0, 3, "Color"),
            (0, 3, "Color"),
            (3, 1, "None"),
        ])

        split = [
            GENERATOR.resolve_vector_binding(
                index, ("Example",), ("split",), components, component)[1:]
            for component in range(4)
        ]
        self.assertEqual(split, [
            (0, 2, "Numeric"),
            (0, 2, "Numeric"),
            (2, 2, "Numeric"),
            (2, 2, "Numeric"),
        ])

    def test_projected_numeric_helper_projects_local_component_labels(self):
        helper_source = """
        constexpr int TupleSize = 3;
        bool EditTuple(const char* label, float* values,
            const std::array<const char*, 3>& componentLabels,
            float minimum, float maximum)
        {
            ImGui::PushID(label);
            for (int component = 0; component < TupleSize; component++) {
                const std::string format = std::string("%.2f ") + componentLabels[component];
                ImGui::SliderFloat("##Value", &values[component], minimum, maximum, format.c_str());
            }
            ImGui::TextUnformatted(label);
            return true;
        }
        """
        feature_source = """
        #define I18N_KEY_PREFIX "feature.example."
        struct Settings { float3 Tuple; };
        void Example::DrawSettings()
        {
            ImGui::SeparatorText(T(TKEY("group"), "Group"));
            const std::array componentLabels = {
                T(TKEY("first"), "First"),
                T(TKEY("second"), "Second"),
                T(TKEY("third"), "Third")
            };
            Widgets::EditTuple(
                T(TKEY("tuple"), "Tuple"),
                &settings.Tuple.x,
                componentLabels,
                -1.f,
                2.f);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            helper_path = Path(directory) / "Widgets.cpp"
            feature_path = Path(directory) / "Example.cpp"
            helper_path.write_text(helper_source, encoding="utf-8")
            feature_path.write_text(feature_source, encoding="utf-8")
            index = GENERATOR.collect_control_index(
                [helper_path, feature_path])

        identity = ("Example", ("Tuple", "x"))
        binding = index.bindings[identity]
        self.assertEqual(binding.label, GENERATOR.LocalizedText(
            "Tuple", "feature.example.tuple"))
        self.assertEqual(binding.category, GENERATOR.LocalizedText(
            "Group", "feature.example.group"))
        self.assertEqual(
            (binding.control_kind, binding.minimum, binding.maximum,
             binding.display_scale),
            ("ProjectedNumeric3", -1.0, 2.0, 1.0))
        self.assertEqual(
            binding.component_labels,
            (GENERATOR.LocalizedText("First", "feature.example.first"),
             GENERATOR.LocalizedText("Second", "feature.example.second"),
             GENERATOR.LocalizedText("Third", "feature.example.third")))
        self.assertEqual([
            GENERATOR.resolve_vector_binding(
                index, ("Example",), ("Tuple",), ("x", "y", "z"), component)[1:]
            for component in range(3)
        ], [(0, 3, "Numeric")] * 3)

    def test_projected_numeric_helper_rejects_transformed_storage(self):
        source = """
        bool EditTuple(const char* label, float* values,
            const std::array<const char*, 3>& componentLabels)
        {
            ImGui::PushID(label);
            for (int component = 0; component < 3; component++) {
                const std::string format = componentLabels[component];
                ImGui::SliderFloat(
                    "##Value", &values[Remap(component)], 0.f, 1.f, format.c_str());
            }
            ImGui::TextUnformatted(label);
            return true;
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Widgets.cpp"
            path.write_text(source, encoding="utf-8")
            helpers = GENERATOR.collect_projected_numeric_helpers([path])
        self.assertEqual(helpers, {})

    def test_projected_numeric_call_rejects_component_count_mismatch(self):
        helper_source = """
        bool EditTuple(const char* label, float* values,
            const std::array<const char*, 3>& componentLabels)
        {
            ImGui::PushID(label);
            for (int component = 0; component < 3; component++) {
                const std::string format = componentLabels[component];
                ImGui::SliderFloat(
                    "##Value", &values[component], 0.f, 1.f, format.c_str());
            }
            ImGui::TextUnformatted(label);
            return true;
        }
        """
        feature_source = """
        struct Settings { float3 Tuple; };
        void Example::DrawSettings()
        {
            const std::array componentLabels = { "First", "Second" };
            EditTuple("Tuple", &settings.Tuple.x, componentLabels);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            helper_path = Path(directory) / "Widgets.cpp"
            feature_path = Path(directory) / "Example.cpp"
            helper_path.write_text(helper_source, encoding="utf-8")
            feature_path.write_text(feature_source, encoding="utf-8")
            index = GENERATOR.collect_control_index(
                [helper_path, feature_path])
        self.assertNotIn(("Example", ("Tuple", "x")), index.bindings)

    def test_projected_numeric_helper_rejects_overloads(self):
        function = """
        bool EditTuple({extra} const char* label, float* values,
            const std::array<const char*, 2>& componentLabels)
        {{
            ImGui::PushID(label);
            for (int component = 0; component < 2; component++) {{
                const std::string format = componentLabels[component];
                ImGui::SliderFloat(
                    "##Value", &values[component], 0.f, 1.f, format.c_str());
            }}
            ImGui::TextUnformatted(label);
            return true;
        }}
        """
        source = function.format(extra="") + function.format(extra="int mode,")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Widgets.cpp"
            path.write_text(source, encoding="utf-8")
            helpers = GENERATOR.collect_projected_numeric_helpers([path])
        self.assertNotIn("EditTuple", helpers)

    def test_indirect_tables_project_only_concrete_numeric_control_flows(self):
        helper_source = r'''
        void EditThreeValues(const char* label, float* values, float speed,
            float min, float max, const char* format) {
            for (int component = 0; component < 3; ++component) {
                ImGui::SetNextItemColorMarker(markers[component]);
                ImGui::DragFloat(label, &values[component], speed, min, max, format);
            }
        }
        '''
        feature_source = r'''
        #define I18N_KEY_PREFIX "feature.example."
        struct ExampleValues { float4 derived; float4 stored; };
        struct ControlRow {
            const char* id;
            const char* label;
            float4 ExampleValues::* value;
            float min;
            float max;
            const char* format;
        };
        std::array<ControlRow, 1> GetDerivedControls() {
            return { ControlRow{ "DerivedId", T(TKEY("derived"), "Derived"),
                &ExampleValues::derived, -1.f, 2.f, "%.2f" } };
        }
        std::array<ControlRow, 1> GetStoredControls() {
            return { ControlRow{ "StoredId", T(TKEY("stored"), "Stored"),
                &ExampleValues::stored, 0.f, 3.f, "%.2f" } };
        }
        template <class Callback>
        void DrawComposite(const ControlRow& control, float& allValue,
            float* sliceValues, Callback callback) {
            ImGui::PushID(control.id);
            if (ImGui::SliderFloat("##All", &allValue, control.min, control.max, control.format))
                callback(allValue);
            EditThreeValues("##Slice", sliceValues, 0.001f,
                control.min, control.max, control.format);
            ImGui::TextUnformatted(control.label);
            ImGui::PopID();
        }
        void DrawDerived(ExampleValues& settings, const ControlRow& control) {
            auto& value = settings.*control.value;
            float allValue = Average(value);
            DrawComposite(control, allValue, &value.x, [&](float changed) { SetAll(value, changed); });
        }
        void DrawStored(ExampleValues& settings, const ControlRow& control) {
            auto& value = settings.*control.value;
            DrawComposite(control, value.x, &value.y, [](float) {});
        }
        template <size_t N>
        void DrawDerivedSet(ExampleValues& settings, const std::array<ControlRow, N>& controls) {
            for (const auto& control : controls) DrawDerived(settings, control);
        }
        template <size_t N>
        void DrawStoredSet(ExampleValues& settings, const std::array<ControlRow, N>& controls) {
            for (const auto& control : controls) DrawStored(settings, control);
        }
        void Example::DrawSettings() {
            if (ImGui::TreeNode(T(TKEY("derived_group"), "Derived Group"))) {
                DrawDerivedSet(settings, GetDerivedControls());
            }
            if (ImGui::TreeNode(T(TKEY("stored_group"), "Stored Group"))) {
                DrawStoredSet(settings, GetStoredControls());
            }
        }
        '''
        with tempfile.TemporaryDirectory() as directory:
            helper_path = Path(directory) / "Widgets.cpp"
            feature_path = Path(directory) / "Example.cpp"
            helper_path.write_text(helper_source, encoding="utf-8")
            feature_path.write_text(feature_source, encoding="utf-8")
            labels, components, aggregate_all = (
                GENERATOR.collect_indirect_numeric_projections(
                    [feature_path, helper_path]))
            opaque_projection = GENERATOR.collect_indirect_numeric_projections(
                [feature_path])

        self.assertEqual(labels[("Example", ("derived", "x"))], (
            "Derived", "Derived Group", "feature.example.derived",
            "feature.example.derived_group", "ProjectedColor3", -1.0, 2.0, 1.0,
            "DragFloat", False, False))
        self.assertEqual(components, {})

        self.assertEqual(labels[("Example", ("stored", "x"))][4], "ProjectedColor4")
        self.assertTrue(aggregate_all[("Example", ("stored", "x"))])
        self.assertEqual(opaque_projection, ({}, {}, {}))

    def test_indirect_numeric_projection_supports_each_vector_arity(self):
        template = r'''
        struct Values { float@N@ value; };
        struct Row { const char* token; const char* text;
            float@N@ Values::* member; float low; float high; };
        std::array<Row, 1> ProvideRows() { return {
            Row{ "Token", "Value", &Values::value, -2.f, 4.f } }; }
        void EditSlice(const Row& row, float& combined, float* slice) {
            ImGui::PushID(row.token);
            ImGui::SliderFloat("##Combined", &combined, row.low, row.high);
            ImGui::DragFloat@N@("##Slice", slice, 0.1f, row.low, row.high);
            ImGui::TextUnformatted(row.text);
        }
        void DrawValue(Values& state, const Row& row) {
            auto& bound = state.*row.member;
            float combined = Fold(bound);
            EditSlice(row, combined, &bound.x);
        }
        template <size_t N>
        void DrawRows(Values& state, const std::array<Row, N>& rows) {
            for (const auto& row : rows) DrawValue(state, row);
        }
        void Sample::DrawSettings() { DrawRows(settings, ProvideRows()); }
        '''
        for arity in (2, 3, 4):
            with self.subTest(arity=arity), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "Sample.cpp"
                path.write_text(template.replace("@N@", str(arity)), encoding="utf-8")
                labels, components, aggregate_all = (
                    GENERATOR.collect_indirect_numeric_projections([path]))
            self.assertEqual(labels[("Sample", ("value", "x"))][4],
                             f"ProjectedNumeric{arity}")
            self.assertEqual(components, {})
            self.assertEqual(aggregate_all, {})

    def test_indirect_shift_slider_projects_vector_numeric(self):
        source = r'''
        struct Values { float3 value; };
        struct Row { const char* token; const char* text;
            float3 Values::* member; float low; float high; };
        std::array<Row, 1> ProvideRows() { return {
            Row{ "Token", "Value", &Values::value, -2.f, 4.f } }; }
        void EditSlice(const Row& row, float& combined, float* slice) {
            ImGui::PushID(row.token);
            ImGui::SliderFloat("##Combined", &combined, row.low, row.high);
            Util::ShiftSlider<3>("##Slice", slice, row.low, row.high);
            ImGui::TextUnformatted(row.text);
        }
        void DrawValue(Values& state, const Row& row) {
            auto& bound = state.*row.member;
            float combined = Fold(bound);
            EditSlice(row, combined, &bound.x);
        }
        template <size_t N>
        void DrawRows(Values& state, const std::array<Row, N>& rows) {
            for (const auto& row : rows) DrawValue(state, row);
        }
        void Sample::DrawSettings() { DrawRows(settings, ProvideRows()); }
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Sample.cpp"
            path.write_text(source, encoding="utf-8")
            labels, _, _ = GENERATOR.collect_indirect_numeric_projections([path])

        self.assertEqual(labels[("Sample", ("value", "x"))][4], "ProjectedNumeric3")

    def test_indirect_numeric_projection_rejects_conflicting_rows(self):
        source = r'''
        #define I18N_KEY_PREFIX "feature.example."
        struct ExampleValues { float4 value; };
        struct ControlRow { const char* id; const char* label;
            float4 ExampleValues::* value; float min; float max; const char* format; };
        std::array<ControlRow, 1> GetFirst() { return {
            ControlRow{ "First", T(TKEY("first"), "First"),
                &ExampleValues::value, 0.f, 1.f, "%.2f" } }; }
        std::array<ControlRow, 1> GetSecond() { return {
            ControlRow{ "Second", T(TKEY("second"), "Second"),
                &ExampleValues::value, 0.f, 1.f, "%.2f" } }; }
        template <class Callback>
        void DrawComposite(const ControlRow& control, float& allValue,
            float* sliceValues, Callback callback) {
            ImGui::PushID(control.id);
            ImGui::SliderFloat("##All", &allValue, control.min, control.max, control.format);
            ImGui::DragFloat3("##Slice", sliceValues, 0.001f,
                control.min, control.max, control.format);
            ImGui::TextUnformatted(control.label);
            ImGui::PopID();
        }
        void DrawValue(ExampleValues& settings, const ControlRow& control) {
            auto& value = settings.*control.value;
            float allValue = Average(value);
            DrawComposite(control, allValue, &value.x, [&](float changed) { SetAll(value, changed); });
        }
        template <size_t N>
        void DrawSet(ExampleValues& settings, const std::array<ControlRow, N>& controls) {
            for (const auto& control : controls) DrawValue(settings, control);
        }
        void Example::DrawSettings() { DrawSet(settings, GetFirst()); DrawSet(settings, GetSecond()); }
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "ambiguous indirect numeric projection"):
                GENERATOR.collect_indirect_numeric_projections([path])

    def test_local_boolean_alias_and_button_choices_are_discovered(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings(Settings& settings)
        {
            bool enabled = settings.Enabled != 0;
            ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &enabled);
            settings.Enabled = enabled;
            if (ImGui::Button(T(TKEY("mode_a"), "Mode A")))
                settings.Mode = 0;
            if (ImGui::Button(T(TKEY("mode_b"), "Mode B")))
                settings.Mode = 1;
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertEqual(
            index.bindings[("Example", ("Enabled",))].control_kind,
            "Checkbox")
        self.assertEqual(
            index.bindings[("Example", ("Mode",))].choices,
            ((0, "Mode A", "feature.example.mode_a"),
             (1, "Mode B", "feature.example.mode_b")))

    def test_typed_draw_helper_controls_are_discovered_by_settings_type(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        using PanelSettings = Example::PanelSettings;
        void DrawPanel(PanelSettings& panel)
        {
            ImGui::SliderFloat(T(TKEY("amount"), "Amount"), &panel.amount, 0.f, 2.f);
            ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &panel.enabled);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        amount = index.bindings[("PanelSettings", ("amount",))]
        enabled = index.bindings[("PanelSettings", ("enabled",))]
        self.assertEqual(amount.label, GENERATOR.LocalizedText(
            "Amount", "feature.example.amount"))
        self.assertEqual(amount.category, GENERATOR.LocalizedText())
        self.assertEqual(amount.control_kind, "SliderFloat")
        self.assertEqual(enabled.control_kind, "Checkbox")

    def test_typed_helper_resolves_static_boolean_ternary_labels(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        using PanelSettings = Example::PanelSettings;
        void DrawPanel(PanelSettings& panel, const bool isInterior)
        {
            ImGui::SliderFloat(
                isInterior ? T(TKEY("interior"), "Interior") :
                             T(TKEY("exterior"), "Exterior"),
                &panel.amount, 0.f, 2.f);
        }
        void Example::DrawSettings()
        {
            DrawPanel(settings.Exterior, false);
            DrawPanel(settings.Interior, true);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        exterior = index.bindings[("Example", ("Exterior", "amount"))]
        interior = index.bindings[("Example", ("Interior", "amount"))]
        self.assertEqual(exterior.label, GENERATOR.LocalizedText(
            "Exterior", "feature.example.exterior"))
        self.assertEqual(interior.label, GENERATOR.LocalizedText(
            "Interior", "feature.example.interior"))

    def test_labeled_draw_helper_projects_heading_to_setting_root(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        struct PanelSettings { float amount; };
        void DrawPanel(const char* label, PanelSettings& panel)
        {
            if (!ImGui::TreeNodeEx(label))
                return;
            ImGui::SliderFloat("Amount", &panel.amount, 0.f, 1.f);
            ImGui::TreePop();
        }
        void Example::DrawAdvanced()
        {
            DrawPanel(T(TKEY("first"), "First"), settings.first);
            DrawPanel(T(TKEY("second"), "Second"), settings.second);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            headings = GENERATOR.collect_labeled_helper_roots([path])
        self.assertEqual(headings[("Example", ("first",))], (
            "First", "feature.example.first"))
        self.assertEqual(headings[("Example", ("second",))], (
            "Second", "feature.example.second"))

    def test_transformed_local_alias_is_not_a_control_binding(self):
        source = """
        void Example::DrawSettings()
        {
            bool disabled = !settings.Enabled;
            ImGui::Checkbox("Disabled", &disabled);
            settings.Enabled = !disabled;
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertNotIn(("Example", ("Enabled",)), index.bindings)

    def test_conflicting_control_labels_fail_closed(self):
        source = """
        void Example::DrawSettings()
        {
            ImGui::SliderFloat("First", &settings.amount, 0.f, 1.f);
            ImGui::SliderFloat("Second", &settings.amount, 0.f, 1.f);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertNotIn(("Example", ("amount",)), index.bindings)

    def test_unlabeled_repeated_checkbox_keeps_named_control_metadata(self):
        controls = (
            'ImGui::Checkbox("##Enabled", &settings.enabled);',
            '''ImGui::SeparatorText(T(TKEY("details"), "Details"));
            ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.enabled);''')
        for order in (controls, controls[::-1]):
            with self.subTest(order=order), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "Example.cpp"
                path.write_text('''#define I18N_KEY_PREFIX "feature.example."
                void Example::DrawSettings() {
                ''' + '\n'.join(order) + "}", encoding="utf-8")
                index = GENERATOR.collect_control_index([path])
                binding = index.bindings[("Example", ("enabled",))]
                self.assertEqual(binding.label, GENERATOR.LocalizedText(
                    "Enabled", "feature.example.enabled"))
                self.assertEqual(binding.category, GENERATOR.LocalizedText(
                    "Details", "feature.example.details"))
                self.assertEqual(binding.source_widget, "Checkbox")
                self.assertEqual(GENERATOR.resolve_editor_semantic(binding, "Boolean"), "Toggle")

    def test_unlabeled_controls_do_not_resolve_incompatible_metadata(self):
        cases = {
            "different bounds": '''
                ImGui::SliderFloat("##Amount", &settings.value, 0.f, 1.f);
                ImGui::SliderFloat("Amount", &settings.value, 0.f, 2.f);''',
            "different widget": '''
                ImGui::DragFloat("##Amount", &settings.value, 1.f, 0.f, 1.f);
                ImGui::SliderFloat("Amount", &settings.value, 0.f, 1.f);''',
            "different categories": '''
                ImGui::SeparatorText(T("section.first", "First"));
                ImGui::Checkbox("##Enabled", &settings.value);
                ImGui::SeparatorText(T("section.second", "Second"));
                ImGui::Checkbox("Enabled", &settings.value);''',
            "two named labels": '''
                ImGui::Checkbox("##Enabled", &settings.value);
                ImGui::Checkbox("First", &settings.value);
                ImGui::Checkbox("Second", &settings.value);''',
            "two named categories": '''
                ImGui::Checkbox("##Enabled", &settings.value);
                ImGui::SeparatorText(T("section.first", "First"));
                ImGui::Checkbox("Enabled", &settings.value);
                ImGui::SeparatorText(T("section.second", "Second"));
                ImGui::Checkbox("Enabled", &settings.value);''',
        }
        for name, controls in cases.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "Example.cpp"
                path.write_text("void Example::DrawSettings() {" + controls + "}", encoding="utf-8")
                index = GENERATOR.collect_control_index([path])
                self.assertNotIn(("Example", ("value",)), index.bindings)

    def test_control_setting_inference_uses_only_the_storage_argument(self):
        self.assertIsNone(GENERATOR.extract_control_setting_path(
            "SliderFloat",
            ['"Value"', '&temporary', 'settings.Minimum', 'settings.Maximum'],
            {}))
        self.assertEqual(
            GENERATOR.extract_control_setting_path(
                "SliderScalar",
                ['"Value"', 'ImGuiDataType_U32', '&settings.Value', '&minimum', '&maximum'],
                {}),
            ("Value",))
        aliases = GENERATOR.collect_local_setting_aliases(
            "bool enabled = settings.Primary || settings.Secondary;")
        self.assertNotIn("enabled", aliases)

    def test_control_setting_inference_keeps_the_alias_member_suffix(self):
        aliases = GENERATOR.collect_local_setting_aliases(
            "auto& group = settings.group;")
        self.assertEqual(aliases.get("group"), ("group",))
        self.assertEqual(
            GENERATOR.extract_control_setting_path(
                "SliderFloat", ['"Amount"', '&group.amount', '0.f', '1.f'], aliases),
            ("group", "amount"))
        self.assertEqual(
            GENERATOR.extract_control_setting_path(
                "SliderFloat", ['"Amount"', '&group', '0.f', '1.f'], aliases),
            ("group",))

    def test_suffix_metadata_requires_an_unambiguous_type_owner(self):
        first = make_control_binding(
            "FirstSettings", ("value",), "First", "SliderFloat")
        second = make_control_binding(
            "SecondSettings", ("value",), "Second", "SliderFloat")
        nested = make_control_binding(
            "ContainerSettings", ("profile", "amount"), "Nested", "SliderFloat")
        index = make_control_index(first, second, nested)
        address = ("nested", "value")
        self.assertIsNone(index.match(("Feature",), address))
        self.assertEqual(
            index.match(("Feature",), address, ("FirstSettings",)).binding,
            first)
        self.assertIsNone(index.match(
            ("Feature",), address, ("FirstSettings", "SecondSettings")))
        self.assertEqual(index.match(
            ("Feature", "LeafRecord"),
            ("profiles", "0", "profile", "amount"),
            ("ContainerSettings", "LeafRecord")).binding, nested)

    def test_feature_owner_precedes_generic_settings_fallback(self):
        feature = make_control_binding(
            "Example", ("amount",), "Feature Amount", "SliderFloat")
        nested = make_control_binding(
            "PanelSettings", ("amount",), "Nested Amount", "InputFloat")
        generic = make_control_binding(
            "Settings", ("amount",), "Generic Amount", "DragFloat")
        index = make_control_index(feature, nested, generic)

        self.assertEqual(
            index.match(
                ("Example", "PanelSettings", "Settings"),
                ("amount",)).binding,
            feature)
        self.assertEqual(
            index.match(("Other", "PanelSettings", "Settings"),
                        ("amount",)).binding,
            nested)
        self.assertEqual(
            index.match(("Other", "Settings"), ("amount",)).binding,
            generic)

    def test_shift_slider_projects_metadata_through_helper(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        using PanelSettings = Example::PanelSettings;
        bool EditVector(const char* label, float* values)
        {
            return Util::ShiftSlider<3>(label, values, -2.f, 4.f);
        }
        void DrawPanel(PanelSettings& panel)
        {
            EditVector(T(TKEY("vector"), "Vector"), &panel.vector.x);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])

        binding = index.bindings[("PanelSettings", ("vector", "x"))]
        self.assertEqual(binding.control_kind, "ShiftSliderFloat3")
        self.assertEqual((binding.minimum, binding.maximum), (-2.0, 4.0))

    def test_member_selector_choices_label_returned_member_contexts(self):
        source = r'''
        #define I18N_KEY_PREFIX "feature.sample."
        struct Page { float amount; };
        struct Config { int selected; Page First; Page Second; };
        Page& SelectPage(Config& config) {
            switch (config.selected) {
            case 1: return config.Second;
            default: return config.First;
            }
        }
        void Panel::DrawSettings(Config& settings) {
            if (ImGui::Button(T(TKEY("first"), "First"))) settings.selected = 0;
            if (ImGui::Button(T(TKEY("second"), "Second"))) settings.selected = 1;
            Page& page = SelectPage(settings);
            ImGui::SliderFloat("Amount", &page.amount, 0.f, 1.f);
        }
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Panel.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertEqual(index.contexts[("Config", ("First",))],
                         GENERATOR.LocalizedText(
                             "First", "feature.sample.first"))
        self.assertEqual(index.contexts[("Config", ("Second",))],
                         GENERATOR.LocalizedText(
                             "Second", "feature.sample.second"))

    def test_index_selector_labels_repeated_array_contexts(self):
        source = r'''
        #define I18N_KEY_PREFIX "feature.sample."
        struct Option { const char* label; float marker; };
        std::array<Option, 3> ProvideOptions() { return {
            Option{ T(TKEY("first"), "First"), 0.f },
            Option{ T(TKEY("second"), "Second"), 1.f },
            Option{ T(TKEY("third"), "Third"), 2.f },
        }; }
        void DrawOption(const Option& option, size_t index, int& selected) {
            if (ImGui::Button("##Pick")) selected = static_cast<int>(index);
            ImGui::TextUnformatted(option.label);
        }
        void DrawSelector(int& selected) {
            const auto options = ProvideOptions();
            for (size_t index = 0; index < options.size(); ++index)
                DrawOption(options[index], index, selected);
        }
        void Panel::DrawSettings() {
            static int selected = 0;
            DrawSelector(selected);
            ImGui::SliderFloat("Amount", &settings.values[selected].amount, 0.f, 1.f);
        }
        '''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Panel.cpp"
            path.write_text(source, encoding="utf-8")
            contexts = GENERATOR.collect_index_selector_contexts([path])
        self.assertEqual(contexts[("Panel", ("values", "0"))],
                         ("First", "feature.sample.first"))
        self.assertEqual(contexts[("Panel", ("values", "1"))],
                         ("Second", "feature.sample.second"))
        self.assertEqual(contexts[("Panel", ("values", "2"))],
                         ("Third", "feature.sample.third"))

    def test_choices_require_two_values_and_reject_conflicts(self):
        identity = ("Example", ("Mode",))
        self.assertEqual(GENERATOR.finalize_ui_choices({
            identity: [(0, "Reset", "")]
        }), {})
        self.assertEqual(GENERATOR.finalize_ui_choices({
            identity: [(0, "Mode A", ""), (0, "Other A", ""),
                       (1, "Mode B", "")]
        }), {})
        self.assertEqual(GENERATOR.finalize_ui_choices({
            identity: [(0, "Mode A", ""), (0, "Mode A", ""),
                       (1, "Mode B", "")]
        })[identity], ((0, "Mode A", ""), (1, "Mode B", "")))

    def test_one_hop_combo_helper_binds_to_typed_setting_member(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        using PageSettings = Example::NestedSettings;

        const char* GetModeLabel(uint32_t value)
        {
            switch (value) {
            case 0: return T(TKEY("mode_a"), "Mode A");
            case 1: return T(TKEY("mode_b"), "Mode B");
            default: return T(TKEY("mode_a"), "Mode A");
            }
        }

        bool DrawModeCombo(uint32_t& storedMode)
        {
            const char* labels[] = { GetModeLabel(0), GetModeLabel(1), };
            int currentMode = static_cast<int>(storedMode);
            const bool changed = ImGui::Combo(
                T(TKEY("mode"), "Mode"), &currentMode, labels, 2);
            if (changed)
                storedMode = static_cast<uint32_t>(currentMode);
            return changed;
        }

        void DrawPageSettings(PageSettings& pageSettings)
        {
            DrawModeCombo(pageSettings.mode);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        identity = ("NestedSettings", ("mode",))
        binding = index.bindings[identity]
        self.assertEqual(binding.label, GENERATOR.LocalizedText(
            "Mode", "feature.example.mode"))
        self.assertEqual(binding.category, GENERATOR.LocalizedText())
        self.assertEqual(binding.control_kind, "Combo")
        self.assertEqual(binding.choices, (
            (0, "Mode A", "feature.example.mode_a"),
            (1, "Mode B", "feature.example.mode_b")))

    def test_one_hop_combo_helper_rejects_transformed_proxy_values(self):
        source = r"""
        using PageSettings = Example::NestedSettings;

        bool DrawModeCombo(uint32_t& storedMode)
        {
            int currentMode = static_cast<int>(storedMode / 10);
            const bool changed = ImGui::Combo("Mode", &currentMode, "Mode A\0Mode B\0");
            if (changed)
                storedMode = static_cast<uint32_t>(currentMode * 10);
            return changed;
        }

        void DrawPageSettings(PageSettings& pageSettings)
        {
            DrawModeCombo(pageSettings.mode);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertNotIn(("NestedSettings", ("mode",)), index.bindings)

    def test_one_hop_combo_helper_rejects_overloaded_helper_names(self):
        source = r"""
        using FirstSettings = Example::FirstSettings;
        using SecondSettings = Example::SecondSettings;

        bool DrawModeCombo(uint32_t& mode)
        {
            return ImGui::Combo("First Mode", (int*)&mode, "First A\0First B\0");
        }

        bool DrawModeCombo(int& mode)
        {
            return ImGui::Combo("Second Mode", &mode, "Second A\0Second B\0");
        }

        void DrawFirstSettings(FirstSettings& settings)
        {
            DrawModeCombo(settings.mode);
        }

        void DrawSecondSettings(SecondSettings& settings)
        {
            DrawModeCombo(settings.mode);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertNotIn(("FirstSettings", ("mode",)), index.bindings)
        self.assertNotIn(("SecondSettings", ("mode",)), index.bindings)

    def test_mapped_combo_helper_uses_stored_values_across_sources(self):
        helper_source = """
        constexpr std::array<const char*, 4> labels = { "128", "256", "512", "1024" };
        constexpr std::array<int, labels.size()> values = { 128, 256, 512, 1024 };

        bool ResolutionCombo(const char* label, int& resolution)
        {
            int index = 0;
            if (!ImGui::Combo(label, &index, labels.data(), static_cast<int>(labels.size())))
                return false;
            resolution = values[index];
            return true;
        }
        """
        feature_source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            Widgets::ResolutionCombo(
                T(TKEY("resolution"), "Resolution"), settings.Resolution);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            helper_path = Path(directory) / "Widgets.cpp"
            feature_path = Path(directory) / "Example.cpp"
            helper_path.write_text(helper_source, encoding="utf-8")
            feature_path.write_text(feature_source, encoding="utf-8")
            index = GENERATOR.collect_control_index(
                [helper_path, feature_path])
        identity = ("Example", ("Resolution",))
        binding = index.bindings[identity]
        self.assertEqual(binding.label, GENERATOR.LocalizedText(
            "Resolution", "feature.example.resolution"))
        self.assertEqual(binding.category, GENERATOR.LocalizedText())
        self.assertEqual(binding.control_kind, "Combo")
        self.assertEqual(binding.choices, (
            (128, "128", ""), (256, "256", ""),
            (512, "512", ""), (1024, "1024", "")))

    def test_mapped_combo_helper_rejects_incomplete_mapping(self):
        source = """
        constexpr std::array<const char*, 2> labels = { "Low", "High" };
        constexpr std::array<int, 3> values = { 128, 256, 512 };
        bool ResolutionCombo(const char* label, int& resolution)
        {
            int index = 0;
            if (!ImGui::Combo(label, &index, labels.data(), 2))
                return false;
            resolution = values[index];
            return true;
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Widgets.cpp"
            path.write_text(source, encoding="utf-8")
            helpers = GENERATOR.collect_mapped_combo_helpers([path])
        self.assertEqual(helpers, {})

    def test_combo_choices_resolve_zero_argument_array_provider(self):
        provider_source = """
        inline const auto& AvailableModes()
        {
            static auto modes = std::array{ "First", "Second", "Third" };
            return modes;
        }
        """
        feature_source = """
        void Example::DrawSettings()
        {
            auto& modes = AvailableModes();
            ImGui::Combo("Mode", &settings.Mode, modes.data(), (int)modes.size());
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            provider_path = Path(directory) / "Modes.h"
            feature_path = Path(directory) / "Example.cpp"
            provider_path.write_text(provider_source, encoding="utf-8")
            feature_path.write_text(feature_source, encoding="utf-8")
            index = GENERATOR.collect_control_index(
                [feature_path], [provider_path, feature_path])
        self.assertEqual(index.bindings[("Example", ("Mode",))].choices, (
            (0, "First", ""), (1, "Second", ""), (2, "Third", "")))

    def test_array_provider_rejects_ambiguous_definitions(self):
        provider_source = """
        inline const auto& AvailableModes()
        {
            static auto modes = std::array{ "First", "Second" };
            return modes;
        }
        """
        feature_source = """
        void Example::DrawSettings()
        {
            auto& modes = AvailableModes();
            ImGui::Combo("Mode", &settings.Mode, modes.data(), (int)modes.size());
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            first = Path(directory) / "First.h"
            second = Path(directory) / "Second.h"
            feature = Path(directory) / "Example.cpp"
            first.write_text(provider_source, encoding="utf-8")
            second.write_text(provider_source, encoding="utf-8")
            feature.write_text(feature_source, encoding="utf-8")
            index = GENERATOR.collect_control_index(
                [feature], [first, second, feature])
        self.assertEqual(
            index.bindings[("Example", ("Mode",))].choices,
            ())

    def test_combo_choice_array_accepts_a_trailing_comma(self):
        body = 'const char* labels[] = { "First", "Second", };'
        self.assertEqual(
            GENERATOR.resolve_combo_choices(body, len(body), "labels", ""),
            [(0, "First", ""), (1, "Second", "")])

    def test_checkbox_control_is_detected(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            ImGui::Checkbox(T(TKEY("enable"), "Enable"),
                            (bool*)&settings.Enable);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertEqual(
            index.bindings[("Example", ("Enable",))].control_kind,
            "Checkbox")

    def test_only_draw_settings_body_is_scanned(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        void Example::DrawSettings()
        {
            ImGui::SliderFloat(T(TKEY("inside"), "Inside"), &settings.Inside, 0.0f, 1.0f);
        }
        void Example::DrawDebug()
        {
            ImGui::SliderFloat(T(TKEY("outside"), "Outside"), &settings.Outside, 0.0f, 1.0f);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        self.assertIn(("Example", ("Inside",)), index.bindings)
        self.assertNotIn(("Example", ("Outside",)), index.bindings)

    def test_pill_tabs_and_same_owner_helpers_keep_numeric_metadata(self):
        source = r'''
void Other::DrawGeneral() { ImGui::Text("Other"); }
void Synthetic::DrawSettings() {
    if (Util::BeginPillTabItem(T("section", "Section"))) {
        DrawGeneral();
        Util::EndPillTabItem();
    }
}
void Synthetic::DrawGeneral() {
    ImGui::SeparatorText(T("density", "Density"));
    ImGui::SliderFloat(T("amount", "Amount"), &settings.amount, 0.f, 1.f);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        binding = index.bindings[("Synthetic", ("amount",))]
        self.assertEqual(binding.category.text, "Density")
        self.assertEqual((binding.minimum, binding.maximum), (0.0, 1.0))

    def test_brace_scoped_categories_match_sss(self):
        base = self.entries_by_id[("SubsurfaceScattering", "BaseProfile", "BlurRadius")]
        human = self.entries_by_id[("SubsurfaceScattering", "HumanProfile", "BlurRadius")]
        samples = self.entries_by_id[("SubsurfaceScattering", "", "BurleySamples")]
        self.assertEqual(base["displayPath"], "Base Profile")
        self.assertEqual(human["displayPath"], "Human Profile")
        self.assertEqual(samples["displayPath"], "")

    def test_persistent_categories_restore_the_enclosing_scope(self):
        for heading in ("", 'ImGui::SeparatorText(T(TKEY("outer"), "Outer"));'):
            source = """
            #define I18N_KEY_PREFIX "feature.example."
            void Example::DrawSettings()
            {
                OUTER_HEADING
                if (settings.Enabled) {
                    ImGui::SeparatorText(T(TKEY("inner"), "Inner"));
                    ImGui::SliderFloat("Inside", &settings.Inside, 0.f, 1.f);
                    if (settings.Nested) {
                        ImGui::SliderFloat("Nested", &settings.NestedValue, 0.f, 1.f);
                    }
                    ImGui::SliderFloat("Same Scope", &settings.SameScope, 0.f, 1.f);
                } else {
                    ImGui::SliderFloat("Sibling", &settings.Sibling, 0.f, 1.f);
                }
                ImGui::SliderFloat("After", &settings.After, 0.f, 1.f);
            }
            """.replace("OUTER_HEADING", heading)
            with self.subTest(heading=heading), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "Example.cpp"
                path.write_text(source, encoding="utf-8")
                index = GENERATOR.collect_control_index([path])
                for key in ("Inside", "NestedValue", "SameScope"):
                    self.assertEqual(index.bindings[("Example", (key,))].category,
                                     GENERATOR.LocalizedText("Inner", "feature.example.inner"))
                outer = (GENERATOR.LocalizedText("Outer", "feature.example.outer")
                         if heading else GENERATOR.LocalizedText())
                for key in ("Sibling", "After"):
                    self.assertEqual(index.bindings[("Example", (key,))].category, outer)

    def test_brace_scoped_categories_match_exponential_height_fog(self):
        root = self.entries_by_id[("ExponentialHeightFog", "", "fogDensity")]
        volumetric = self.entries_by_id[
            ("ExponentialHeightFog", "", "volumetricFogStartDistance")]
        noise = self.entries_by_id[
            ("ExponentialHeightFog", "", "volumetricFogNoiseScale")]
        self.assertEqual(root["displayPath"], "Density and Height")
        self.assertEqual(volumetric["displayPath"], "")
        self.assertEqual(noise["displayPath"], "Volumetric Noise")
        self.assertIn("SceneControllable", noise["flags"])

    def test_debug_section_settings_use_debug_display_path(self):
        debug = self.entries_by_id[
            ("ScreenSpaceGI", "", "DebugUseUnjitteredCameraReconstruction")]
        self.assertEqual(debug["displayPath"], "Debug")
        self.assertIn("SceneControllable", debug["flags"])

    def test_safe_editor_metadata(self):
        ripple_lifetime = self.entries_by_id[
            ("WetnessEffects", "", "RippleLifetime")]
        resolution_mode = self.entries_by_id[
            ("ScreenSpaceGI", "", "ResolutionMode")]
        fog_density = self.entries_by_id[
            ("ExponentialHeightFog", "", "fogDensity")]
        self.assertEqual(ripple_lifetime["editorSemantic"], "Numeric")
        self.assertFalse(ripple_lifetime["hasNumericBounds"])
        self.assertIn("SceneControllable", ripple_lifetime["flags"])
        self.assertEqual(resolution_mode["editorSemantic"], "Choice")
        self.assertEqual([choice[0] for choice in resolution_mode["choices"]], [0, 1, 2])
        self.assertEqual((fog_density["minimum"], fog_density["maximum"]), (0.0, 1.0))

    def test_custom_ui_setting_is_scene_controllable_text(self):
        lut_path = self.entries_by_id[("PostProcessing", "LUT/settings", "LutPath")]
        self.assertEqual(lut_path["type"], "String")
        self.assertEqual(lut_path["editorSemantic"], "Text")
        self.assertIn("SceneControllable", lut_path["flags"])
        self.assertNotIn("Hidden", lut_path["flags"])
        self.assertNotIn("Transitionable", lut_path["flags"])

    def test_post_processing_sub_feature_enabled_is_scene_toggle(self):
        enabled = self.entries_by_id[("PostProcessing", "COD Bloom", "enabled")]
        self.assertEqual(enabled["type"], "Boolean")
        self.assertIn("SceneControllable", enabled["flags"])

    def test_cinematic_camera_controls_have_owned_storage_and_serialized_paths(self):
        entries = [entry for entry in self.entries
                   if entry["feature"] == "PostProcessing" and
                   entry["path"].split("/")[0] == "cinematic_camera"]
        self.assertEqual(len(entries), 22)
        for entry in entries:
            with self.subTest(path=entry["path"], key=entry["key"]):
                self.assertTrue(entry["addressable"])
                self.assertTrue(entry["access"].startswith("cinematicCamera.settings."))
                self.assertIn("SceneControllable", entry["flags"])
                self.assertNotIn("Hidden", entry["flags"])
        enabled = self.entries_by_id[("PostProcessing", "cinematic_camera", "Enabled")]
        self.assertEqual(enabled["editorSemantic"], "Toggle")
        for axis in ("x", "y"):
            focus = self.entries_by_id[("PostProcessing", "cinematic_camera/Focus/ScreenPointUV", axis)]
            self.assertEqual(focus["serializedPath"], "cinematic_camera/Focus")
            self.assertEqual(focus["serializedKey"], "ScreenPointUV")
            self.assertEqual(focus["displayScale"], 100.0)
            self.assertEqual((focus["minimum"], focus["maximum"]), (0.0, 1.0))

    def test_explicit_proxy_binds_a_derived_temporary(self):
        source = r'''
void Synthetic::DrawSettings() {
    float display = provider ? provider->amount : settings.amount;
    {
        const SettingsControl::ProxyScope proxy(&settings.amount, 1.0f);
        ImGui::SliderFloat(T("amount", "Amount"), &display, 2.f, 8.f);
    }
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        binding = index.bindings[("Synthetic", ("amount",))]
        self.assertEqual((binding.minimum, binding.maximum), (2.0, 8.0))
        self.assertEqual(binding.control_kind, "SliderFloat")

    def test_checkbox_adapters_are_toggles(self):
        source = '''void Synthetic::DrawSettings() {
            Util::CheckboxFlag(T("enabled", "Enabled"), settings.enabled);
            Util::InvertedCheckbox(T("show", "Show"), &settings.hidden);
        }'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        binding = index.bindings[("Synthetic", ("enabled",))]
        self.assertEqual(GENERATOR.resolve_editor_semantic(binding, "Integer"), "Toggle")
        self.assertEqual(binding.source_widget, "Checkbox")
        inverted = index.bindings[("Synthetic", ("hidden",))]
        self.assertEqual(inverted.control_kind, "InvertedCheckbox")
        self.assertEqual(GENERATOR.resolve_editor_semantic(inverted, "Boolean"), "Toggle")
        self.assertEqual(GENERATOR.SOURCE_WIDGET_ENTRY_POINTS[inverted.source_widget], ("Checkbox",))

    def test_custom_path_controls_are_discovered_from_the_shared_contract(self):
        source = r'''
const SettingsControl::SettingIdentity identity{ "Synthetic", { "layer", "settings" }, "assetPath" };
void Synthetic::DrawSettings() { SettingsControl::DrawPathControls(identity, path, error, Validate); }
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            controls = GENERATOR.collect_custom_path_controls([path])
        self.assertEqual(controls, {("Synthetic", ("layer", "settings"), "assetPath")})

    def test_string_choice_controls_are_discovered_from_the_shared_contract(self):
        source = r'''
void Synthetic::DrawSettings() {
    SettingsControl::StringChoice(T("synthetic.mode", "Mode"), settings.mode,
        [](std::string& selected) { return DrawChoices(selected); });
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        binding = index.bindings[("Synthetic", ("mode",))]
        self.assertEqual(binding.label.text, "Mode")
        self.assertEqual(binding.label.key, "synthetic.mode")
        self.assertEqual(GENERATOR.resolve_editor_semantic(binding, "String"), "Text")
        self.assertEqual(GENERATOR.resolve_editor_semantic(binding, "String", True), "None")

    def test_same_class_serialization_delegate_is_discovered(self):
        source = r'''
void Synthetic::SaveSettings(json& output) { SaveCurrent(output); }
void Synthetic::SaveCurrent(json& destination) { destination = settings; }
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            roots = GENERATOR.collect_save_roots([path])
        self.assertEqual(roots["Synthetic"], "settings")

    def test_manual_nested_serialization_keeps_member_paths(self):
        source = 'void Synthetic::SaveSettings(json& output) { output["Amount"] = settings.amount; }'
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            fields = GENERATOR.collect_direct_persisted_fields(
                [path], {"Synthetic": {"settings": "Settings"}},
                {"Synthetic": {"Settings": {"amount": "float"}}})
        self.assertEqual(fields["Synthetic"], [("Amount", "Float", "settings.amount")])

    def test_resolver_addresses_respect_member_access_without_losing_metadata(self):
        for declaration in ("struct", "class"):
            with self.subTest(declaration=declaration), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "src").mkdir()
                (root / "src/SyntheticFeature.h").write_text(f'''
{declaration} SyntheticFeature : public Feature {{
    bool defaultMember = true;
public:
    bool visibleMember = true;
    bool hiddenMember = true;
    struct Settings {{ float amount = 1.0f; }} settings;
    std::string GetShortName() {{ return "Synthetic"; }}
    std::string GetName() {{ return "Synthetic Feature"; }}
protected:
    bool protectedMember = true;
private:
    bool privateMember = true;
    struct PrivateSettings {{ float amount = 1.0f; }} privateSettings;
}};
''', encoding="utf-8")
                (root / "src/SyntheticFeature.cpp").write_text('''
void SyntheticFeature::SaveSettings(json& output) {
    output["Default"] = defaultMember;
    output["Visible"] = visibleMember;
    output["Hidden"] = hiddenMember;
    output["Nested"] = settings.amount;
    output["Protected"] = protectedMember;
    output["Private"] = privateMember;
    output["PrivateNested"] = privateSettings.amount;
}
void SyntheticFeature::DrawSettings() {
    ImGui::Checkbox("Visible", &visibleMember);
    ImGui::Checkbox("Private", &privateMember);
    ImGui::SliderFloat("Nested amount", &settings.amount, 1.0f, 16.0f);
}
''', encoding="utf-8")
                entries = GENERATOR.build_entries(root)
                by_key = {entry["key"]: entry for entry in entries}
                self.assertEqual(set(by_key), {
                    "Default", "Visible", "Hidden", "Nested",
                    "Protected", "Private", "PrivateNested"})
                for key, entry in by_key.items():
                    self.assertIn("Persisted", entry["flags"])
                    self.assertEqual(entry["serializedKey"], key)
                    expected = key in {"Visible", "Hidden", "Nested"} or (
                        key == "Default" and declaration == "struct")
                    self.assertEqual(entry["addressable"], expected, key)
                self.assertIn("Hidden", by_key["Hidden"]["flags"])
                self.assertIn("Hidden", by_key["Private"]["flags"])
                self.assertIn("SceneControllable", by_key["Nested"]["flags"])
                self.assertEqual(by_key["Nested"]["displayName"], "Nested amount")
                self.assertEqual(by_key["Nested"]["maximum"], 16.0)
                output = root / "generated"
                GENERATOR.write_catalog(entries, output)
                adapters = (output / "FeatureSceneSettingsAdapters.generated.cpp").read_text(
                    encoding="utf-8")
                self.assertIn("&typedFeature->hiddenMember", adapters)
                self.assertIn("&typedFeature->settings.amount", adapters)
                for member in ("privateMember", "protectedMember", "privateSettings.amount"):
                    self.assertNotIn(f"&typedFeature->{member}", adapters)
                self.assertEqual("&typedFeature->defaultMember" in adapters,
                                 declaration == "struct")
    def test_post_processing_lens_proxies_are_scene_controls(self):
        for path, keys in (("Depth of Field/settings", ("FocalLength", "FNumber", "SensorWidthMM",
                                                       "ManualFocusPlane", "TransitionSpeed",
                                                       "BokehBladeCount", "BokehBladeRoundness",
                                                       "HighlightShapeRotationAngle")),
                           ("Camera/settings", ("LensFOV",)),
                           ("Lens Flare/settings", ("ApertureBlades", "FStop", "ApertureRotation")),
                           ("Physical Glare/settings", ("ApertureBlades", "FStop", "ApertureRotation")),
                           ("Vignette/settings", ("FocalLength",))):
            for key in keys:
                with self.subTest(path=path, key=key):
                    entry = self.entries_by_id[("PostProcessing", path, key)]
                    self.assertIn("SceneControllable", entry["flags"])
                    self.assertTrue(entry["sourceWidget"])

    def test_numeric_metadata_uses_raw_bounds_and_display_scale(self):
        source = r'''
void Synthetic::DrawSettings() {
    Util::PercentageSlider(T("amount", "Amount"), &settings.amount, 0.f, 100.f);
    ImGui::SliderAngle(T("angle", "Angle"), &settings.angle, 0.f, 90.f);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Synthetic.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])
        percentage = index.bindings[("Synthetic", ("amount",))]
        angle = index.bindings[("Synthetic", ("angle",))]
        self.assertEqual((percentage.minimum, percentage.maximum, percentage.display_scale), (0.0, 1.0, 100.0))
        self.assertAlmostEqual(angle.maximum, math.pi / 2.0)
        self.assertAlmostEqual(angle.display_scale, 180.0 / math.pi)

    def test_transformed_shift_slider_helper_preserves_numeric_transform(self):
        source = """
        #define I18N_KEY_PREFIX "feature.example."
        bool EditExposure(float* values)
        {
            float displayed[3];
            for (int index = 0; index < 3; ++index)
                displayed[index] = log2(values[index]);
            const bool changed = Util::ShiftSlider<3>(
                T(TKEY("exposure"), "Exposure"), displayed, -4.f, 4.f);
            for (int index = 0; index < 3; ++index)
                values[index] = exp2(displayed[index]);
            return changed;
        }
        void Example::DrawSettings()
        {
            EditExposure(&settings.exposure.x);
        }
        """
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Example.cpp"
            path.write_text(source, encoding="utf-8")
            index = GENERATOR.collect_control_index([path])

        binding = index.bindings[("Example", ("exposure", "x"))]
        self.assertEqual(binding.control_kind, "ShiftSliderFloat3")
        self.assertEqual(binding.numeric_transform, "Log2")
        self.assertEqual((binding.minimum, binding.maximum), (0.0625, 16.0))

    def test_catalog_satisfies_the_build_time_minimum(self):
        GENERATOR.validate_entries(self.entries, *CMAKE_CATALOG_FLOORS)

    def test_unified_water_controls_keep_flat_paths_and_live_widget_bindings(self):
        controls = {
            "ShoreDepthBlendRangeUnits": ("Edge Fade Depth", 0.0, 20.0, ""),
            "ShallowFallbackMaxDistance": ("Shallow Fallback Max Distance", 0.0, 65536.0, ""),
            "ShallowFallbackStrength": ("Shallow Fallback Strength", 0.0, 1.0, ""),
            "DeepConnectionProbeReachUnits": ("Connection Search Reach", 0.0, 768.0, "Debug"),
            "DeepContextDepthUnits": ("Deep Context Depth", 32.0, 384.0, "Debug"),
            "DeepContextTransitionUnits": ("Deep Context Transition", 4.0, 128.0, "Debug"),
            "ShallowSurfaceDepthRangeUnits": ("Shallow Surface Depth", 16.0, 256.0, "Debug"),
            "ShoreContactMinFadePixels": ("Minimum Edge Fade Width", 0.0, 4.0, "Debug"),
        }
        water = {entry["key"]: entry for entry in self.entries
                 if entry["feature"] == "UnifiedWater"}
        self.assertEqual(set(water), {*controls, "UseOpenShadersDepthBehaviour"})
        for key, entry in water.items():
            with self.subTest(key=key):
                self.assertEqual(entry["path"], "")
                self.assertEqual(entry["serializedPath"], "")
                self.assertEqual(entry["serializedKey"], key)
                self.assertTrue(entry["addressable"])
                self.assertIn(CONTROLLABLE_FLAG, entry["flags"])
        for key, (label, minimum, maximum, category) in controls.items():
            with self.subTest(key=key):
                entry = water[key]
                self.assertEqual(entry["displayName"], label)
                self.assertEqual(entry["displayPath"], category)
                self.assertEqual(entry["access"], f"shallowSettings.{key}")
                self.assertEqual(entry["sourceWidget"], "SliderFloat")
                self.assertEqual((entry["minimum"], entry["maximum"]), (minimum, maximum))
                self.assertTrue(entry["hasNumericBounds"])
                self.assertTrue(entry["clampNumericInput"])
                self.assertEqual(entry["enabledByKey"], "UseOpenShadersDepthBehaviour")
                self.assertEqual(entry["enabledByValue"], 0)
        legacy = water["UseOpenShadersDepthBehaviour"]
        self.assertEqual(legacy["displayName"], "Use Legacy {brand} Depth Behaviour")
        self.assertEqual(legacy["displayPath"], "Debug")
        self.assertEqual(legacy["sourceWidget"], "Checkbox")
        self.assertEqual(legacy["access"], "debugSettings.UseOpenShadersDepthBehaviour")

    def test_catalog_validation_rejects_lost_scene_bindings(self):
        # Persisted-but-hidden entries alone must not satisfy the gate.
        persisted_only = [
            dict(entry, flags="SceneSettingsCatalog::SettingFlag::Persisted")
            for entry in self.entries]
        with self.assertRaises(ValueError):
            GENERATOR.validate_entries(persisted_only, *CMAKE_CATALOG_FLOORS)

    def test_catalog_validation_rejects_a_feature_losing_every_binding(self):
        # One feature's bindings vanishing must fail even while the totals stay healthy.
        largest = max(
            {entry["feature"] for entry in self.entries},
            key=lambda feature: sum(1 for entry in self.entries if entry["feature"] == feature))
        survivors = [entry for entry in self.entries if entry["feature"] != largest]
        padding = [
            dict(entry, key=f"{entry['key']}Pad{index}")
            for index, entry in enumerate(survivors[:len(self.entries) - len(survivors)])]
        feature_count = len({entry["feature"] for entry in self.entries if CONTROLLABLE_FLAG in entry.get("flags", "")})
        with self.assertRaises(ValueError):
            GENERATOR.validate_entries(survivors + padding, *CMAKE_CATALOG_FLOORS[:2], feature_count)

    def test_settings_component_discovery_is_feature_agnostic(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            feature_header = root / "CompositeFeature.h"
            feature_source = root / "CompositeFeature.cpp"
            component_header = root / "ExampleComponent.h"
            feature_header.write_text(
                "struct CompositeFeature : Feature {};", encoding="utf-8")
            feature_source.write_text(
                "components[0] = std::make_unique<ExampleComponent>();",
                encoding="utf-8")
            component_header.write_text(
                'struct ExampleComponent { '
                'std::string GetType() const { return "Example"; } '
                'std::string GetDisplayName() const { '
                'return T("feature.example.name", "Example Display"); } };',
                encoding="utf-8")
            features = {
                "CompositeFeature": {
                    "short": "CompositeFeature",
                    "name": "Composite Feature",
                    "source": str(feature_header),
                }
            }
            components = GENERATOR.collect_settings_components(
                features, [feature_header, feature_source, component_header])
        self.assertEqual(
            components["CompositeFeature"],
            [("ExampleComponent", "Example", "components",
              "Example Display", "feature.example.name")])

    def test_component_manual_boolean_persistence_requires_matching_ui(self):
        source = r'''
        components[0] = std::make_unique<ExampleComponent>();
        void CompositeFeature::DrawSettings() {
            for (auto& item : components)
                ImGui::Checkbox(T("feature.sample.enabled", "Enabled"), &item->enabled);
        }
        void CompositeFeature::SaveSettings(json& output) {
            for (auto& item : components)
                output[item->GetType()] = { { "enabled", item->enabled } };
        }
        '''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            feature_header = root / "CompositeFeature.h"
            feature_source = root / "CompositeFeature.cpp"
            component_header = root / "ExampleComponent.h"
            feature_header.write_text("struct CompositeFeature : Feature {};",
                                      encoding="utf-8")
            feature_source.write_text(source, encoding="utf-8")
            component_header.write_text(
                'struct ExampleComponent { '
                'std::string GetType() const { return "Example"; } };',
                encoding="utf-8")
            features = {"CompositeFeature": {
                "short": "CompositeFeature", "name": "Composite Feature",
                "source": str(feature_header)}}
            paths = [feature_header, feature_source, component_header]
            components = GENERATOR.collect_settings_components(features, paths)
            controls = GENERATOR.collect_component_persisted_controls(
                features, components)
        self.assertEqual(controls["CompositeFeature"], [
            ("components", "enabled", "enabled",
             ("Enabled", "feature.sample.enabled"))])

    def test_save_roots_discover_const_save_settings(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "ConstFeature.cpp"
            source.write_text(
                "void ConstFeature::SaveSettings(json& output) const { output = settings; }",
                encoding="utf-8")
            roots = GENERATOR.collect_save_roots([source])
        self.assertEqual(roots["ConstFeature"], "settings")

    def test_direct_persisted_fields_discover_const_save_settings(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "ConstFeature.cpp"
            source.write_text(
                'void ConstFeature::SaveSettings(json& output) const { output["scale"] = scale; }',
                encoding="utf-8")
            fields = GENERATOR.collect_direct_persisted_fields(
                [source], {"ConstFeature": {"scale": "float"}})
        self.assertEqual(fields["ConstFeature"], [("scale", "Float", "scale")])

    def test_nested_type_candidates_walk_every_enclosing_scope(self):
        self.assertEqual(
            GENERATOR.nested_type_candidates("Feature::Settings", "Inner"),
            ["Inner", "Feature::Settings::Inner", "Feature::Inner"])

    def _serialized_component_fixture(self, directory, draw_settings=""):
        root = Path(directory)
        feature_header = root / "CompositeFeature.h"
        feature_source = root / "CompositeFeature.cpp"
        child_header = root / "ExampleChild.h"
        feature_header.write_text(
            "struct CompositeFeature : Feature { "
            "std::vector<std::unique_ptr<ExampleChild>> components; };",
            encoding="utf-8")
        child_header.write_text(
            'struct ExampleChild { '
            'std::string GetName() const { return "child"; } '
            'std::string GetDisplayName() const { '
            'return T("feature.child.name", "Child Display"); } };',
            encoding="utf-8")
        feature_source.write_text(
            'void CompositeFeature::Populate() {\n'
            '    components.emplace_back(std::make_unique<ExampleChild>());\n'
            '}\n'
            f'{draw_settings}'
            'void CompositeFeature::SaveSettings(json& output) {\n'
            '    json objects;\n'
            '    for (auto& item : components) {\n'
            '        json saved;\n'
            '        item->SaveSettings(saved);\n'
            '        objects[std::string(item->GetName())] = std::move(saved);\n'
            '    }\n'
            '    output["children"] = std::move(objects);\n'
            '}\n',
            encoding="utf-8")
        features = {"CompositeFeature": {
            "short": "CompositeFeature", "name": "Composite Feature",
            "source": str(feature_header)}}
        return features, [feature_header, feature_source, child_header]

    def test_serialized_child_settings_are_discovered(self):
        with tempfile.TemporaryDirectory() as directory:
            components = GENERATOR.collect_serialized_settings_components(
                *self._serialized_component_fixture(directory))
        self.assertEqual(components, [GENERATOR.SerializedSettingsComponent(
            "CompositeFeature", "ExampleChild", ("children", "child"),
            "Child Display", "feature.child.name", "")])

    def test_serialized_child_settings_record_their_control_scope(self):
        draw_settings = (
            'void CompositeFeature::DrawSettings() {\n'
            '    auto& entry = components[index];\n'
            '    auto name = entry->GetName();\n'
            '    ImGui::PushID(name.data(), name.data() + name.size());\n'
            '}\n')
        with tempfile.TemporaryDirectory() as directory:
            components = GENERATOR.collect_serialized_settings_components(
                *self._serialized_component_fixture(directory, draw_settings))
        self.assertEqual([child.control_scope for child in components], ["child"])

    def test_discovered_unconverted_control_uses_generic_fallback(self):
        binding = make_control_binding(
            "Example", ("flags",), "Flags", "CheckboxFlags")
        self.assertEqual(
            GENERATOR.resolve_editor_semantic(binding, "Integer"), "Generic")
        self.assertEqual(
            GENERATOR.resolve_editor_semantic(None, "Integer"), "None")
        self.assertEqual(
            GENERATOR.resolve_editor_semantic(binding, "Integer", True), "None")

    def test_unmatched_aggregate_components_stay_hidden(self):
        unmatched = [
            entry for entry in self.entries
            if entry["serializedComponent"] >= 0 and
            entry["editorSemantic"] == "None"
        ]
        self.assertTrue(unmatched)
        self.assertTrue(all("Hidden" in entry["flags"] for entry in unmatched))

    def test_dynamic_callback_parameters_keep_stable_serialized_addresses(self):
        header = r'''
struct SyntheticFeature : Feature {
    struct Settings {
        std::array<float4, 2> parameters;
        std::array<float4, 2> readonly;
        std::array<float4, 2> copied;
        std::array<float4, 2> unused;
        float gain;
    } settings;
    std::string GetShortName() { return "Synthetic"; }
    std::string GetName() { return "Synthetic Feature"; }
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    SyntheticFeature::Settings, parameters, readonly, copied, unused, gain)
'''
        source = r'''
bool EditGain(float* values) {
    float displayed[1];
    for (int index = 0; index < 1; ++index)
        displayed[index] = log2(values[index]);
    const bool changed = ImGui::SliderFloat("Gain", displayed, -4.f, 4.f);
    for (int index = 0; index < 1; ++index)
        values[index] = exp2(displayed[index]);
    return changed;
}
struct DynamicEditor {
    using Parameters = std::array<float4, 2>;
    std::function<void(Parameters&)> draw;
    std::function<void(const Parameters&)> inspect;
    std::function<void(Parameters)> copy;
    static DynamicEditor Make() {
        return { [](Parameters& values) { EditGain(&values[0].x); }, {}, {} };
    }
};
void SyntheticFeature::DrawSettings() {
    if (ImGui::TreeNode(T("feature.synthetic.gain_options", "Gain Options"))) {
        EditGain(&settings.gain);
        ImGui::TreePop();
    }
    auto& values = settings.parameters;
    editors[selected].draw(values);
    editors[selected].inspect(settings.readonly);
    editors[selected].copy(settings.copied);
    editors[selected].draw(Clone(settings.unused));
}
void SyntheticFeature::Update() {
    editors[selected].draw(settings.unused);
}
void SyntheticFeature::SaveSettings(json& output) { output = settings; }
'''
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "src").mkdir()
            (root / "src/SyntheticFeature.h").write_text(header, encoding="utf-8")
            (root / "src/SyntheticFeature.cpp").write_text(source, encoding="utf-8")
            entries = GENERATOR.build_entries(root)
            GENERATOR.validate_entries(entries, 1)
        dynamic = [entry for entry in entries if entry["path"].startswith("parameters/")]
        self.assertEqual(len(dynamic), 8)
        self.assertEqual(len({(entry["path"], entry["key"]) for entry in dynamic}), 8)
        for entry in dynamic:
            with self.subTest(path=entry["path"], key=entry["key"]):
                self.assertEqual(entry["editorSemantic"], "Numeric")
                self.assertIn("SettingFlag::SceneControllable", entry["flags"])
                self.assertIn("SettingFlag::Transitionable", entry["flags"])
                self.assertEqual(entry["serializedPath"], "parameters")
                self.assertEqual(entry["serializedKey"], entry["path"].split("/")[-1])
                self.assertEqual(entry["serializedComponent"], "xyzw".index(entry["key"]))
        for entry in entries:
            if entry not in dynamic and entry["key"] != "gain":
                self.assertIn("SettingFlag::Hidden", entry["flags"])
        gain = next(entry for entry in dynamic if entry["path"] == "parameters/0" and entry["key"] == "x")
        self.assertEqual(gain["displayName"], "Gain")
        self.assertEqual(gain["numericTransform"], "Log2")
        self.assertEqual((gain["minimum"], gain["maximum"]), (0.0625, 16.0))
        self.assertEqual(gain["treeScope"], "")
        scoped_gain = next(entry for entry in entries if entry["key"] == "gain")
        self.assertEqual(scoped_gain["displayName"], "Gain")
        self.assertEqual(scoped_gain["treeScope"], "Gain Options")
        self.assertEqual(scoped_gain["treeScopeKey"], "feature.synthetic.gain_options")

    def test_generated_metadata_contains_display_scale(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            GENERATOR.write_catalog(self.entries, output)
            header = (output / "SceneSettingsCatalog.generated.h").read_text(encoding="utf-8")
            source = (output / "SceneSettingsCatalog.generated.cpp").read_text(encoding="utf-8")
        self.assertIn("double displayScale;", header)
        self.assertIn("NumericTransform numericTransform;", header)
        self.assertIn("std::string_view displayPathKeys;", header)
        self.assertIn("std::string_view componentDisplayName;", header)
        self.assertIn("bool aggregateAll;", header)
        self.assertIn("Generic,", header)
        self.assertIn(repr(180.0 / math.pi), source)

    def test_generated_find_setting_uses_sorted_catalog(self):
        entries = sorted(
            self.entries[:3],
            key=lambda entry: (entry["feature"], entry["path"], entry["key"]),
            reverse=True,
        )
        expected = sorted(
            entries,
            key=lambda entry: (entry["feature"], entry["path"], entry["key"]),
        )
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            GENERATOR.write_catalog(entries, output)
            source = (output / "SceneSettingsCatalog.generated.cpp").read_text(
                encoding="utf-8")
        positions = [source.index(
            f'"{entry["feature"]}", "{entry["featureName"]}", '
            f'"{entry["path"]}", "{entry["key"]}"')
            for entry in expected]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("std::lower_bound(", source)
        self.assertNotIn("kSceneSettingLookupIndices", source)
        self.assertNotIn("for (const auto& setting : kSceneSettings)", source)

    def test_generated_choices_retain_localized_display_names(self):
        entry = dict(next(item for item in self.entries if item["choices"]))
        entry["choices"] = ((4, 'First "choice"', "feature.example.first"),
                            (9, "Second", "feature.example.second"))
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            GENERATOR.write_catalog([entry], output)
            header = (output / "SceneSettingsCatalog.generated.h").read_text(encoding="utf-8")
            source = (output / "SceneSettingsCatalog.generated.cpp").read_text(encoding="utf-8")
        self.assertIn("const std::int64_t* choices;", header)
        self.assertIn("const ChoiceDisplayMetadata* choiceDisplay;", header)
        self.assertIn('First \\"choice\\"', source)
        self.assertIn('"feature.example.first"', source)
        self.assertIn('"Second", "feature.example.second"', source)

    def test_feature_adapters_are_separate_from_catalog_policy(self):
        component_entry = {
            "featureClass": "CompositeFeature",
            "feature": "CompositeFeature",
            "featureName": "Composite Feature",
            "include": "CompositeFeature.h",
            "path": "Example/settings",
            "key": "amount",
            "displayName": "Amount",
            "displayNameKey": "",
            "displayPath": "Example",
            "selectorPath": "Example",
            "selectorPathKeys": "-",
            "serializedPath": "Example/settings",
            "serializedKey": "amount",
            "serializedComponent": -1,
            "aggregateSemantic": "None",
            "aggregateStart": -1,
            "aggregateCount": 0,
            "type": "Float",
            "flags": "SceneSettingsCatalog::SettingFlag::Persisted",
            "editorSemantic": "Numeric",
            "minimum": 0.0,
            "maximum": 1.0,
            "displayScale": 1.0,
            "hasNumericBounds": True,
            "invertedDisplay": False,
            "choices": (),
            "access": "settings.amount",
            "componentClass": "ExampleComponent",
            "componentType": "Example",
            "componentContainer": "components",
            "enabledByKey": "",
            "enabledByPath": "",
            "enabledByValue": -1,
        }
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            GENERATOR.write_catalog([component_entry], output)
            source = (output / "SceneSettingsCatalog.generated.cpp").read_text(encoding="utf-8")
            adapters = (output / "FeatureSceneSettingsAdapters.generated.cpp").read_text(
                encoding="utf-8")
        self.assertNotIn('#include "Features/', source)
        self.assertNotIn("static_cast<", source)
        self.assertIn("RegisterControlResolver", adapters)
        self.assertIn("typedFeature->components", adapters)
        self.assertIn('candidate->GetType() == "Example"', adapters)
        self.assertIn("static_cast<ExampleComponent*>", adapters)
        self.assertNotIn("FindSettingsComponent", adapters)

    def test_features_without_addressable_settings_have_no_control_resolver(self):
        template = next(entry for entry in self.entries if not entry["componentClass"])
        direct = dict(template, featureClass="AddressableFeature", feature="AddressableFeature",
                      featureName="Addressable Feature", include="AddressableFeature.h",
                      path="settings", key="visible", access="settings.visible", addressable=True)
        hidden = dict(direct, featureClass="MetadataOnlyFeature", feature="MetadataOnlyFeature",
                      featureName="Metadata Only Feature", include="MetadataOnlyFeature.h",
                      key="hidden", access="settings.hidden", addressable=False)
        component = dict(hidden, key="component", componentClass="PrivateComponent",
                         componentType="Private", componentContainer="components")
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            GENERATOR.write_catalog([direct, hidden, component], output)
            catalog = (output / "SceneSettingsCatalog.generated.cpp").read_text(encoding="utf-8")
            adapters = (output / "FeatureSceneSettingsAdapters.generated.cpp").read_text(
                encoding="utf-8")
        self.assertIn('"MetadataOnlyFeature", "Metadata Only Feature", "settings", "hidden"', catalog)
        self.assertIn('"MetadataOnlyFeature", "Metadata Only Feature", "settings", "component"', catalog)
        self.assertNotIn("ResolveMetadataOnlyFeatureSceneSettingControl", adapters)
        self.assertNotIn("registeredMetadataOnlyFeatureSceneSettings", adapters)
        self.assertIn("ResolveAddressableFeatureSceneSettingControl", adapters)
        self.assertIn("registeredAddressableFeatureSceneSettings", adapters)
        self.assertIn("&typedFeature->settings.visible", adapters)

    def test_persisted_vectors_and_arrays_are_cataloged_as_scalar_components(self):
        vector_entries = [
            entry for entry in self.entries
            if entry["serializedComponent"] >= 0
        ]
        self.assertTrue(vector_entries)
        self.assertTrue(all(entry["type"] == "Float" for entry in vector_entries))
        self.assertTrue(all(
            entry["path"].startswith(entry["serializedPath"]) and
            entry["serializedKey"] and
            entry["serializedComponent"] < 4
            for entry in vector_entries))

    def test_discovered_choices_have_distinct_values(self):
        choices = [entry for entry in self.entries if entry["editorSemantic"] == "Choice"]
        self.assertTrue(choices)
        for entry in choices:
            values = [choice[0] for choice in entry["choices"]]
            self.assertEqual(len(values), len(set(values)))

    def test_ui_bound_numeric_without_static_bounds_remains_controllable(self):
        numeric = [entry for entry in self.entries
                   if entry["editorSemantic"] == "Numeric" and not entry["hasNumericBounds"]]
        self.assertTrue(numeric)
        self.assertTrue(all("SceneControllable" in entry["flags"] for entry in numeric))

    def test_physical_sky_wind_binds_serialized_vector_components(self):
        for velocity in ("lowVelocity", "highVelocity"):
            for index, component in enumerate(("x", "y")):
                with self.subTest(velocity=velocity, component=component):
                    entry = self.entries_by_id[
                        ("PhysicalSky", f"cloudLayer/wind/{velocity}", component)]
                    self.assertIn("SceneControllable", entry["flags"])
                    self.assertIn("Transitionable", entry["flags"])
                    self.assertEqual(entry["sourceWidget"], "SliderFloat2")
                    self.assertEqual(entry["serializedPath"], "cloudLayer/wind")
                    self.assertEqual(entry["serializedKey"], velocity)
                    self.assertEqual(entry["serializedComponent"], index)
                    self.assertEqual(entry["aggregateCount"], 2)
                    self.assertEqual(entry["aggregateStart"], 0)
                    self.assertEqual((entry["minimum"], entry["maximum"]), (-80.0, 80.0))

    def test_hidden_persisted_values_have_no_editor(self):
        hidden = [
            entry for entry in self.entries
            if "Persisted" in entry["flags"] and "Hidden" in entry["flags"]
        ]
        self.assertTrue(hidden)
        self.assertTrue(all(entry["editorSemantic"] == "None" for entry in hidden))

    def test_allow_and_deny_policy_are_explicit_and_exclusive(self):
        for entry in self.entries:
            allowed = "SceneControllable" in entry["flags"]
            denied = "Hidden" in entry["flags"]
            self.assertNotEqual(allowed, denied)
            self.assertEqual(allowed, entry["editorSemantic"] != "None")

    def test_unmapped_source_widget_fails_validation(self):
        entries = [{
            "feature": "Foo", "path": "", "key": "Bar",
            "flags": "SceneSettingsCatalog::SettingFlag::SceneControllable",
            "editorSemantic": "Scalar", "sourceWidget": "KnobWidget",
        }]
        with self.assertRaises(ValueError) as caught:
            GENERATOR.validate_entries(entries, 1, 1, 1)
        self.assertIn("KnobWidget", str(caught.exception))

    def test_percentage_slider_maps_onto_slider_float(self):
        self.assertEqual(
            GENERATOR.SOURCE_WIDGET_ENTRY_POINTS["PercentageSlider"], ("SliderFloat",))
        entries = [{
            "feature": "Foo", "path": "", "key": "Bar",
            "flags": "SceneSettingsCatalog::SettingFlag::SceneControllable",
            "editorSemantic": "Scalar", "sourceWidget": "PercentageSlider",
        }]
        GENERATOR.validate_entries(entries, 1, 1, 1)
        self.assertEqual(GENERATOR.required_entry_points(entries), ["SliderFloat"])

    def test_suffix_bound_aggregates_preserve_parent_categories(self):
        header = r'''
struct Payload {
    float3 vector;
    std::array<float, 3> values;
    std::array<float3, 2> vectors;
};
struct SyntheticFeature : Feature {
    struct Settings { Payload outer; } settings;
    std::string GetShortName() { return "Synthetic"; }
    std::string GetName() { return "Synthetic Feature"; }
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Payload, vector, values, vectors)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(SyntheticFeature::Settings, outer)
'''
        source = r'''
void SyntheticFeature::SaveSettings(json& output) { output = settings; }
'''
        bindings = {}
        for path in (("vector",), ("values",), ("vectors", "0"), ("vectors", "1")):
            bindings[("Payload", path)] = GENERATOR.ControlBinding(
                "Payload", path, GENERATOR.LocalizedText("Amount"),
                GENERATOR.LocalizedText("Section", "feature.synthetic.section"),
                "SliderFloat3", 0.0, 1.0, source_widget="SliderFloat3")
        control_index = GENERATOR.ControlIndex(bindings, {}, {}, {}, set())
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "src").mkdir()
            (root / "src/SyntheticFeature.h").write_text(header, encoding="utf-8")
            (root / "src/SyntheticFeature.cpp").write_text(source, encoding="utf-8")
            with patch.object(GENERATOR, "collect_control_index", return_value=control_index):
                entries = GENERATOR.build_entries(root)
            GENERATOR.validate_entries(entries, 12)
            self.assertEqual(len(entries), 12)
            for entry in entries:
                with self.subTest(path=entry["path"], key=entry["key"]):
                    expected = "outer/Section/vectors" if entry["path"].startswith("outer/vectors/") else "outer/Section"
                    self.assertEqual(entry["displayPath"], expected)
                    self.assertEqual(entry["aggregateCount"], 3)


    def test_combo_calls_resolve_provider_aliases_and_value_tables(self):
        providers = {"getSpaces": (("sRGB", ""), ("ACEScg", "feature.fixture.acescg"))}
        body = 'auto& spaces = getSpaces();\nUtil::Combo("Space", &space, spaces);\n'
        aliased = GENERATOR.resolve_combo_call_choices(
            body, body.index("Util::Combo"), ['"Space"', "&space", "spaces"],
            "feature.fixture.", "", {}, providers)
        self.assertEqual(aliased, [(0, "sRGB", ""), (1, "ACEScg", "feature.fixture.acescg")])

        source = (
            'constexpr std::array<const char*, 3> labels = { "128", "256", "512" };\n'
            "constexpr std::array<int, labels.size()> values = { 128, 256, 512 };\n")
        table = GENERATOR.resolve_combo_call_choices(
            "", 0, ['"Size"', "&size", "labels.data()", "values", "1"],
            "feature.fixture.", source, {}, {})
        self.assertEqual(table, [(128, "128", ""), (256, "256", ""), (512, "512", "")])


    def test_same_named_structs_in_namespaces_keep_their_own_fields(self):
        header = r'''
namespace First
{
    struct Tuning
    {
        float gain = 1.0f;
    };
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Tuning, gain)
}

namespace Second::Inner
{
    struct Tuning
    {
        float strengthA = 1.0f, strengthB = 2.0f;
        float plainA, plainB;
        bool enabled = false;
    };
    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Tuning, enabled)
}
'''
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "Tuning.h"
            path.write_text(header, encoding="utf-8")
            bodies = GENERATOR.collect_struct_bodies([path])
            self.assertEqual(GENERATOR.collect_nlohmann_macros([path]), {
                "First::Tuning": ["gain"], "Second::Inner::Tuning": ["enabled"]})
        self.assertEqual(
            GENERATOR.parse_struct_fields(bodies["First::Tuning"][0]), {"gain": "float"})
        self.assertEqual(
            GENERATOR.parse_struct_fields(bodies["Second::Inner::Tuning"][0]),
            {"strengthA": "float", "strengthB": "float", "plainA": "float", "plainB": "float", "enabled": "bool"})


    def test_std_array_label_tables_resolve_combo_choices(self):
        body = r'''
const std::array<const char*, kMaxStyle + 1> styleLabels{
    T(TKEY("style_0"), "Style 0"),
    T(TKEY("style_1"), "Style 1"),
};
Util::Combo("Style", &tuning.style, styleLabels);
'''
        choices = GENERATOR.resolve_combo_choices(
            body, body.index("Util::Combo"), "styleLabels", "feature.fixture.")
        self.assertEqual([(index, label) for index, label, _ in choices], [(0, "Style 0"), (1, "Style 1")])


    def test_double_braced_std_array_label_tables_keep_every_choice(self):
        body = r'''
const std::array<const char*, 2> styleLabels{{
    T(TKEY("style_0"), "Style 0"),
    T(TKEY("style_1"), "Style 1"),
}};
Util::Combo("Style", &tuning.style, styleLabels);
'''
        choices = GENERATOR.resolve_combo_choices(
            body, body.index("Util::Combo"), "styleLabels", "feature.fixture.")
        self.assertEqual([(index, label) for index, label, _ in choices], [(0, "Style 0"), (1, "Style 1")])



if __name__ == "__main__":
    unittest.main()
