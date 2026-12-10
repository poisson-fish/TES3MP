import importlib.util
import json
import pathlib
import tempfile
import unittest
from unittest import mock


REPOSITORY_ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT_PATH = REPOSITORY_ROOT / "scripts" / "run_tes3mp_runtime_safety.py"
WORKFLOW_PATH = REPOSITORY_ROOT / ".github" / "workflows" / "ci.yml"
PRESETS_PATH = REPOSITORY_ROOT / "components" / "tes3mp" / "CMakePresets.json"
CMAKE_MODULE_PATH = REPOSITORY_ROOT / "cmake" / "TES3MPRuntimeSafety.cmake"
COMPONENT_CMAKE_PATH = REPOSITORY_ROOT / "components" / "tes3mp" / "CMakeLists.txt"
TESTS_CMAKE_PATH = REPOSITORY_ROOT / "components" / "tes3mp" / "tests" / "CMakeLists.txt"

SPEC = importlib.util.spec_from_file_location("run_tes3mp_runtime_safety", SCRIPT_PATH)
assert SPEC and SPEC.loader
safety = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(safety)


class RuntimeSafetyRunnerTests(unittest.TestCase):
    def test_every_expected_compiled_source_exists(self):
        missing = [
            relative
            for relative in sorted(safety.EXPECTED_COMPILED_SOURCES)
            if not (safety.SOURCE_DIR / relative).is_file()
        ]
        self.assertEqual(missing, [])

    def test_profiles_are_separate_and_fuzzing_is_asan_only(self):
        safety.validate_request("asan-ubsan", 30, host="Linux")
        safety.validate_request("tsan", 0, host="Linux")
        with self.assertRaisesRegex(safety.RuntimeSafetyError, "only in the ASan"):
            safety.validate_request("tsan", 1, host="Linux")
        with self.assertRaisesRegex(safety.RuntimeSafetyError, "only on Linux"):
            safety.validate_request("asan-ubsan", 0, host="Windows")

    def test_profile_environment_is_strict_and_has_no_suppressions(self):
        with mock.patch.object(
            safety, "find_tool", side_effect=["/usr/bin/clang-18", "/usr/bin/clang++-18"]
        ):
            asan = safety.profile_environment("asan-ubsan", {})
        self.assertEqual(asan["CC"], "/usr/bin/clang-18")
        self.assertEqual(asan["CXX"], "/usr/bin/clang++-18")
        self.assertEqual(
            asan["ASAN_OPTIONS"],
            "halt_on_error=1:detect_leaks=1:detect_container_overflow=1",
        )
        self.assertEqual(asan["UBSAN_OPTIONS"], "halt_on_error=1:print_stacktrace=1")
        self.assertFalse(any("suppress" in key.lower() for key in asan))

        with mock.patch.object(
            safety, "find_tool", side_effect=["/usr/bin/clang-18", "/usr/bin/clang++-18"]
        ):
            tsan = safety.profile_environment(
                "tsan", {"ASAN_OPTIONS": "bad", "LSAN_OPTIONS": "suppressions=bad"}
            )
        self.assertEqual(tsan["TSAN_OPTIONS"], "halt_on_error=1")
        self.assertNotIn("ASAN_OPTIONS", tsan)
        self.assertNotIn("LSAN_OPTIONS", tsan)

    def test_commands_use_named_presets_and_bounded_fuzz_arguments(self):
        self.assertEqual(
            safety.configure_command("cmake", "asan-ubsan"),
            ["cmake", "--preset", "tes3mp-safety-asan-ubsan", "--fresh"],
        )
        self.assertEqual(
            safety.build_command("cmake", "tsan"),
            [
                "cmake",
                "--build",
                "--preset",
                "tes3mp-safety-tsan",
                "--parallel",
                "4",
            ],
        )
        self.assertEqual(
            safety.test_command("ctest", "asan-ubsan"),
            ["ctest", "--preset", "tes3mp-safety-asan-ubsan", "--output-on-failure"],
        )
        command = safety.fuzz_command("asan-ubsan", 30, pathlib.Path("artifacts"))
        self.assertIn("-max_total_time=30", command)
        self.assertIn("-timeout=5", command)
        self.assertIn("-rss_limit_mb=512", command)
        self.assertIn("-max_len=256", command)
        frame_command = safety.fuzz_command(
            "asan-ubsan",
            30,
            pathlib.Path("artifacts"),
            target="tes3mp_protocol_frame_fuzz",
            corpus_dir=safety.PROTOCOL_FRAME_CORPUS_DIR,
            maximum_input_bytes=safety.MAX_PROTOCOL_FRAME_BYTES + 1,
        )
        self.assertIn("tes3mp_protocol_frame_fuzz", frame_command[0])
        self.assertIn("-max_len=65549", frame_command)
        handshake_command = safety.fuzz_command(
            "asan-ubsan",
            30,
            pathlib.Path("artifacts"),
            target="tes3mp_protocol_handshake_fuzz",
            corpus_dir=safety.PROTOCOL_HANDSHAKE_CORPUS_DIR,
            maximum_input_bytes=safety.TES3MP_SESSION_CONTROL_MAX_BYTES + 1,
        )
        self.assertIn("tes3mp_protocol_handshake_fuzz", handshake_command[0])
        self.assertIn("-max_len=4097", handshake_command)
        exchange_command = safety.fuzz_command(
            "asan-ubsan",
            30,
            pathlib.Path("artifacts"),
            target="tes3mp_protocol_exchange_fuzz",
            corpus_dir=safety.PROTOCOL_EXCHANGE_CORPUS_DIR,
            maximum_input_bytes=safety.TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES + 1,
        )
        self.assertIn("tes3mp_protocol_exchange_fuzz", exchange_command[0])
        self.assertIn("-max_len=65537", exchange_command)
        pose_command = safety.fuzz_command(
            "asan-ubsan",
            30,
            pathlib.Path("artifacts"),
            target="tes3mp_protocol_pose_fuzz",
            corpus_dir=safety.PROTOCOL_POSE_CORPUS_DIR,
            maximum_input_bytes=safety.TES3MP_PRESENTATION_SAMPLE_MAX_BYTES + 1,
        )
        self.assertIn("tes3mp_protocol_pose_fuzz", pose_command[0])
        self.assertIn("-max_len=1025", pose_command)

    def test_seed_corpus_is_bounded_and_covers_length_boundaries(self):
        records = safety.verify_corpus()
        self.assertLessEqual(len(records), safety.MAX_CORPUS_FILES)
        self.assertTrue(all(record["bytes"] <= safety.MAX_CORPUS_FILE_BYTES for record in records))
        sizes = {record["bytes"] for record in records}
        self.assertIn(101, sizes)
        self.assertTrue(any(size > safety.MAX_SPATIAL_SNAPSHOT_BYTES for size in sizes))
        attributes = (REPOSITORY_ROOT / ".gitattributes").read_text(encoding="utf-8")
        self.assertIn("components/tes3mp/tests/fuzz/corpus/** binary", attributes)
        frame_records = safety.verify_protocol_frame_corpus()
        self.assertGreaterEqual(len(frame_records), 2)
        self.assertTrue(all(record["bytes"] <= safety.MAX_CORPUS_FILE_BYTES for record in frame_records))
        handshake_records = safety.verify_protocol_handshake_corpus()
        self.assertGreaterEqual(len(handshake_records), 2)
        self.assertTrue(
            all(record["bytes"] <= safety.MAX_CORPUS_FILE_BYTES for record in handshake_records)
        )
        auth_records = safety.verify_protocol_authentication_corpus()
        self.assertGreaterEqual(len(auth_records), 2)
        self.assertTrue(
            all(record["bytes"] <= safety.MAX_CORPUS_FILE_BYTES for record in auth_records)
        )
        exchange_records = safety.verify_protocol_exchange_corpus()
        self.assertGreaterEqual(len(exchange_records), 2)
        self.assertTrue(
            all(record["bytes"] <= safety.MAX_CORPUS_FILE_BYTES for record in exchange_records)
        )
        pose_records = safety.verify_protocol_pose_corpus()
        self.assertGreaterEqual(len(pose_records), 2)
        self.assertTrue(
            all(record["bytes"] <= safety.MAX_CORPUS_FILE_BYTES for record in pose_records)
        )
        character_records = safety.verify_character_creation_corpus()
        self.assertGreaterEqual(len(character_records), 2)
        self.assertTrue(
            all(record["bytes"] <= safety.TES3MP_LATEST_WINS_SNAPSHOT_MAX_BYTES for record in character_records)
        )

    def test_every_bounded_decoder_has_a_fuzzer_corpus_and_production_golden_seed(self):
        registry = safety.verify_decoder_registry()
        self.assertEqual(
            {record["decoder"] for record in registry},
            {
                "decodeSpatialEntitySnapshot",
                "decodeProtocolFrame",
                "decodeClientHello",
                "decodeServerHello",
                "decodeSessionRejected",
                "decodeAuthenticationRequest",
                "decodeAuthenticationAccepted",
                "decodeAuthenticationRejected",
                "decodeReliableOperation",
                "decodeLatestWinsSnapshot",
                "decodeReliableObservationBatch",
                "decodeReliableInterestBaseline",
                "decodeSessionResyncRequest",
                "decodeClientVrPoseSample",
                "decodeServerVrPoseSnapshot",
                "decodeClientCharacterCreationCommand",
                "decodeReliableCharacterProfile",
            },
        )
        for record in registry:
            self.assertTrue((safety.SOURCE_DIR / record["source"]).is_file())
            self.assertTrue(safety.CORPUS_DIRECTORIES[record["corpus"]].is_dir())
            if record["decoder"] != "decodeSpatialEntitySnapshot":
                self.assertIsNotNone(record["valid_seed"])
                self.assertRegex(record["valid_seed"]["sha256"], r"^[0-9a-f]{64}$")

    def test_presets_keep_normal_build_clean_and_safety_profiles_exclusive(self):
        data = json.loads(PRESETS_PATH.read_text(encoding="utf-8"))
        configure = {preset["name"]: preset for preset in data["configurePresets"]}
        normal = configure["tes3mp-standalone"]
        self.assertNotIn("cacheVariables", normal)
        asan = configure["tes3mp-safety-asan-ubsan"]["cacheVariables"]
        self.assertEqual(asan["TES3MP_ENABLE_ASAN_UBSAN"], True)
        self.assertEqual(asan["TES3MP_ENABLE_TSAN"], False)
        self.assertEqual(asan["TES3MP_BUILD_FUZZERS"], True)
        tsan = configure["tes3mp-safety-tsan"]["cacheVariables"]
        self.assertEqual(tsan["TES3MP_ENABLE_ASAN_UBSAN"], False)
        self.assertEqual(tsan["TES3MP_ENABLE_TSAN"], True)
        self.assertEqual(tsan["TES3MP_BUILD_FUZZERS"], False)

    def test_cmake_policy_instruments_owned_targets_and_rejects_bad_profiles(self):
        data = json.loads(PRESETS_PATH.read_text(encoding="utf-8"))
        module = CMAKE_MODULE_PATH.read_text(encoding="utf-8")
        component = COMPONENT_CMAKE_PATH.read_text(encoding="utf-8")
        tests_cmake = TESTS_CMAKE_PATH.read_text(encoding="utf-8")
        self.assertIn("TES3MP_ENABLE_ASAN_UBSAN AND TES3MP_ENABLE_TSAN", module)
        self.assertIn("TES3MP_BUILD_FUZZERS AND NOT TES3MP_ENABLE_ASAN_UBSAN", module)
        self.assertIn('CMAKE_SYSTEM_NAME STREQUAL "Linux"', module)
        self.assertIn('CMAKE_CXX_COMPILER_VERSION MATCHES "^18\\\\."', module)
        self.assertNotIn("suppress", module.lower())
        self.assertIn("tes3mp_enable_runtime_safety(${target})", component)
        self.assertIn("tes3mp_enable_runtime_safety(${target})", tests_cmake)
        self.assertIn("tes3mp_enable_libfuzzer(${target})", tests_cmake)
        for target in (
            "tes3mp_protocol_tests",
            "tes3mp_transport_tests",
            "tes3mp_server_core_tests",
            "tes3mp_client_session_tests",
        ):
            self.assertIn(f"tes3mp_add_test({target}", tests_cmake)
        for fuzzer in (
            "tes3mp_spatial_round_trip_fuzz",
            "tes3mp_protocol_frame_fuzz",
            "tes3mp_protocol_handshake_fuzz",
            "tes3mp_protocol_authentication_fuzz",
            "tes3mp_protocol_exchange_fuzz",
            "tes3mp_protocol_pose_fuzz",
            "tes3mp_character_creation_protocol_fuzz",
        ):
            self.assertIn(f"tes3mp_add_fuzzer({fuzzer}", tests_cmake)
        self.assertIn("TES3MP_TEST_TSAN_ALLOCATOR_INTERPOSITION=1", tests_cmake)
        self.assertIn("--verify-corpus", tests_cmake)
        self.assertIn("add_test(NAME tes3mp_corpus_${corpus}", tests_cmake)
        asan_preset = next(
            preset
            for preset in data["buildPresets"]
            if preset["name"] == "tes3mp-safety-asan-ubsan"
        )
        self.assertIn("tes3mp_protocol_handshake_fuzz", asan_preset["targets"])
        self.assertIn("tes3mp_protocol_authentication_fuzz", asan_preset["targets"])
        self.assertIn("tes3mp_protocol_exchange_fuzz", asan_preset["targets"])
        self.assertIn("tes3mp_protocol_pose_fuzz", asan_preset["targets"])
        self.assertIn("tes3mp_character_creation_protocol_fuzz", asan_preset["targets"])
        test_presets = {preset["name"] for preset in data.get("testPresets", [])}
        self.assertIn("tes3mp-safety-asan-ubsan", test_presets)
        self.assertIn("tes3mp-safety-tsan", test_presets)
        adapter = (REPOSITORY_ROOT / "apps" / "openmw" / "tes3mp" / "CMakeLists.txt").read_text(
            encoding="utf-8"
        )
        self.assertIn("tes3mp_enable_runtime_safety(openmw_tes3mp_adapter)", adapter)

    def test_compile_command_check_requires_every_owned_source_to_be_instrumented(self):
        with tempfile.TemporaryDirectory() as temporary:
            build_dir = pathlib.Path(temporary)
            entries = []
            for relative in sorted(safety.EXPECTED_COMPILED_SOURCES):
                entries.append(
                    {
                        "directory": str(REPOSITORY_ROOT),
                        "file": str(safety.SOURCE_DIR / relative),
                        "command": "clang++-18 -fsanitize=thread -c source.cpp",
                    }
                )
            (build_dir / "compile_commands.json").write_text(
                json.dumps(entries), encoding="utf-8"
            )
            observed = safety.verify_instrumented_compile_commands("tsan", build_dir)
            self.assertEqual(set(observed), safety.EXPECTED_COMPILED_SOURCES)

            entries[0]["command"] = "clang++-18 -c source.cpp"
            (build_dir / "compile_commands.json").write_text(
                json.dumps(entries), encoding="utf-8"
            )
            with self.assertRaisesRegex(safety.RuntimeSafetyError, "omitted instrumentation"):
                safety.verify_instrumented_compile_commands("tsan", build_dir)

    def test_workflow_is_pinned_bounded_phase_exit_only_and_retains_failures(self):
        workflow = WORKFLOW_PATH.read_text(encoding="utf-8")
        self.assertIn("runs-on: ubuntu-24.04", workflow)
        self.assertEqual(workflow.count("timeout-minutes: 20"), 1)
        self.assertIn("--profile asan-ubsan --fuzz-seconds 30", workflow)
        self.assertNotIn("--profile tsan", workflow)
        self.assertEqual(workflow.count("if: failure()"), 1)
        self.assertNotIn("@main", workflow)
        self.assertIn("actions/checkout@de0fac2e4500dabe0009e67214ff5f5447ce83dd", workflow)
        self.assertIn("actions/upload-artifact@ea165f8d65b6e75b540449e92b4886f43607fa02", workflow)


if __name__ == "__main__":
    unittest.main()
