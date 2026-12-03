import json
import os
from pathlib import Path
import runpy
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest import mock


SOURCE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SOURCE / "linux"))
import companion


def write_json(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data), encoding="utf-8")


def fake_steamvr(root):
    tool = root / "Steam Library/SteamVR" / companion.VRPATHREG
    tool.parent.mkdir(parents=True)
    tool.write_text(
        f"""#!{sys.executable}
import json
import os
from pathlib import Path
import sys

path = Path(os.environ["VR_PATHREG_OVERRIDE"])
data = json.loads(path.read_text())
paths = data["external_drivers"] or []
if sys.argv[1] == "adddriver":
    paths.append(sys.argv[2])
elif sys.argv[1] == "removedriver":
    paths.remove(sys.argv[2])
else:
    raise SystemExit(2)
data["external_drivers"] = paths or None
path.write_text(json.dumps(data))
""",
        encoding="utf-8",
    )
    tool.chmod(0o755)
    return tool.parents[2]


class CompanionTest(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.settings = self.root / ".config/GalaxyXR/CustomHeadset/settings.json"
        self.registry = self.root / ".config/openvr/openvrpaths.vrpath"
        self.proc = self.root / "proc"
        self.proc.mkdir()

    def test_driver_defaults_and_expert_dimensions(self):
        defaults, expert = companion.load_settings(self.settings)
        self.assertFalse(expert)
        config = (SOURCE / "src/Config/Config.h").read_text(encoding="utf-8")
        for key, value in defaults.items():
            self.assertRegex(config, rf"\b{key}\s*=\s*{json.dumps(value)};")
        write_json(self.settings, {"galaxyXr": {"vrlinkExtraKeys": {"overrideRenderHeight": None}}})
        self.assertTrue(companion.load_settings(self.settings)[1])

    @unittest.skipUnless(os.environ.get("GXR_STREAM_SETTINGS_TEST"), "requires compiled stream helper")
    def test_native_stream_settings_apply_restore_and_preserve_outside_edits(self):
        driver = self.root / "package"
        helper = driver / "bin/linux64/galaxyxr-stream-settings"
        helper.parent.mkdir(parents=True)
        helper.symlink_to(os.environ["GXR_STREAM_SETTINGS_TEST"])
        settings_dir = self.root / "Steam/config"
        settings_dir.mkdir(parents=True)
        write_json(self.registry, {"config": [str(settings_dir)]})
        settings = settings_dir / "steamvr.vrsettings"
        settings.write_text('{"driver_vrlink":{"targetBandwidth":200,"OSCOutPort":9015},"opaque":-1e+9999}')
        journal = self.settings.with_name("linux-stream-changes.json")
        values = {"encodeWidth": 3072, "streamFormatWidth": 1536, "targetBandwidth": 250}
        companion.change_stream_settings(driver, self.registry, journal, values, proc=self.proc)
        self.assertTrue(journal.is_file())
        data = companion.read_object(settings)["driver_vrlink"]
        self.assertEqual({key: data[key] for key in values}, values)
        self.assertFalse(data["automaticBandwidth"])
        self.assertEqual(data["OSCOutPort"], 9015)
        companion.change_stream_settings(driver, self.registry, journal, proc=self.proc, sharpening=(True, 37))
        sharpened = companion.read_object(settings)["driver_vrlink"]
        self.assertEqual(sharpened, {**data, "useSharpening": True, "sharpeningStrength": 0.37})
        settings.write_text(settings.read_text().replace('"encodeWidth": 3072', '"encodeWidth": 2048'))
        companion.change_stream_settings(driver, self.registry, journal, proc=self.proc)
        self.assertEqual(companion.read_object(settings)["driver_vrlink"],
                         {"targetBandwidth": 200, "encodeWidth": 2048, "OSCOutPort": 9015})
        self.assertIn("-1e+9999", settings.read_text())
        self.assertFalse(journal.exists())

    @unittest.skipUnless(os.environ.get("GXR_STREAM_SETTINGS_TEST"), "requires compiled stream helper")
    def test_stream_queue_applies_only_requested_settings_before_launch(self):
        driver = self.root / "package"
        helper = driver / "bin/linux64/galaxyxr-stream-settings"
        helper.parent.mkdir(parents=True)
        helper.symlink_to(os.environ["GXR_STREAM_SETTINGS_TEST"])
        settings_dir = self.root / "Steam/config"
        write_json(self.registry, {"config": [str(settings_dir)]})
        settings = settings_dir / "steamvr.vrsettings"
        saved = {"encodeWidth": 3072, "streamFormatWidth": 1536, "targetBandwidth": 200.00000000000003,
                 "recommendedBandwidthMbit": 250, "automaticBandwidth": False, "displayFrequency": 90}
        write_json(settings, {"driver_vrlink": saved})
        journal = self.settings.with_name("linux-stream-changes.json")
        process = self.proc / "123"
        process.mkdir()
        comm = process / "comm"
        comm.write_text("vrserver\n")
        self.assertTrue(companion.edit_stream_requests(driver, self.registry, journal,
                        {"targetBandwidth": 250}, self.proc))
        self.assertTrue(companion.edit_stream_requests(driver, self.registry, journal,
                        {"encodeWidth": 1704, "useSharpening": True, "sharpeningStrength": 0.35}, self.proc))
        self.assertEqual(companion.read_object(settings)["driver_vrlink"], saved)
        self.assertFalse(journal.exists())
        self.assertEqual(companion.read_object(companion.pending_stream_path(journal)),
                         {"targetBandwidth": 250, "encodeWidth": 1704, "useSharpening": True,
                          "sharpeningStrength": 0.35})
        with self.assertRaises(ValueError):
            companion.before_steamvr(driver, self.registry, journal, ["vrstartup"], self.proc)
        comm.unlink()
        process.rmdir()
        with mock.patch.object(companion.os, "execvp") as launch:
            companion.before_steamvr(driver, self.registry, journal, ["vrstartup", "--option"], self.proc)
            launch.assert_called_once_with("vrstartup", ["vrstartup", "--option"])
        self.assertEqual(companion.read_object(settings)["driver_vrlink"],
                         {**saved, "targetBandwidth": 250, "encodeWidth": 1704,
                          "useSharpening": True, "sharpeningStrength": 0.35})
        self.assertFalse(companion.pending_stream_path(journal).exists())
        companion.change_stream_settings(driver, self.registry, journal, proc=self.proc)
        self.assertEqual(companion.read_object(settings)["driver_vrlink"], saved)

    def test_stream_diagnostics_reports_last_nonempty_sample(self):
        log_dir = self.root / "log"
        log_dir.mkdir()
        write_json(self.registry, {"log": [str(log_dir)]})
        (log_dir / "driver_vrlink.txt").write_text(
            "[VideoVulkan] slice count: 9\nSVLHMDDriver::Activate: Connected headset\n"
            "Stream views 1536x1536, outer 1024x1024 (target square view size 1536)\n"
            "m_eChosenRateControlMode: 4\n"
            "Client already configured for 90.000900\n[VideoVulkan] slice count: 4\n"
            "[VideoVulkan]    uWidth: 1536\n[VideoVulkan]    uHeight: 6144\n"
            "[ProblemAttribution] 800 frames, outcomes: DisplayedLate 21\n" + ("x" * 510 + "\n") * 260 +
            "[ProblemAttribution] 0 frames, no problems\n")
        self.assertEqual(companion.stream_log_summary(self.registry),
                         {"surface": (1536, 6144), "views": (1536, 1536, 1024, 1024),
                          "slices": 4, "rate_control": 4, "refresh": 90.0009, "sample": (800, 21)})

    def test_encoder_snapshot_distinguishes_current_and_previous_process(self):
        snapshot = self.root / "linux-encoder-status.json"
        status = {"pid": 41, "codec": "HEVC", "luma_bits": 8, "chroma_bits": 8, "width": 1536,
                  "height": 6144, "rate_mode": 4, "average_bps": 200000000, "peak_bps": 250000000,
                  "keyframe_budget_bytes": 0}
        write_json(snapshot, status)
        self.assertEqual(companion.encoder_status(snapshot, self.proc), (status, False))
        process = self.proc / "41"
        process.mkdir()
        (process / "comm").write_text("vrserver\n")
        self.assertEqual(companion.encoder_status(snapshot, self.proc), (status, True))
        write_json(snapshot, {**status, "peak_bps": "250Mbps"})
        self.assertEqual(companion.encoder_status(snapshot, self.proc), (None, False))

    def test_dashboard_reads_allocated_requests_and_pending_edits(self):
        config = self.root / "steam-config"
        write_json(self.registry, {"config": [str(config)]})
        write_json(config / "steamvr.vrsettings",
                   {"driver_vrlink": {"targetBandwidth": 200, "recommendedBandwidthMbit": 250}})
        pending = self.settings.with_name("linux-stream-pending.json")
        write_json(pending, {"targetBandwidth": 240})
        with mock.patch.dict(os.environ, {"HOME": str(self.root), "VR_PATHREG_OVERRIDE": str(self.registry)}):
            status = companion.dashboard_command(self.root, "--dashboard-status", [])
            self.assertTrue(status["pending"])
            self.assertEqual(status["requests"]["targetBandwidth"], 240)
            self.assertEqual(status["requests"]["recommendedBandwidthMbit"], 250)
            self.assertEqual(status["limits"]["streamFormatWidth"], (1, 1536))
            self.assertEqual(status["requests"]["renderWidth"], 3552)
            self.assertEqual(status["requests"]["brightness"], 1.0)
            companion.dashboard_command(self.root, "--dashboard-save", ['{"renderHeight":3600}'])
            companion.dashboard_command(self.root, "--dashboard-save", ['{"enabled":true,"vibrance":-12,"gamma":2.35}'])
            self.assertEqual(companion.load_settings(self.settings)[0]["renderHeight"], 3600)
            self.assertEqual(companion.load_color_settings(self.settings)["vibrance"], -12)
            self.assertEqual(companion.load_color_settings(self.settings)["gamma"], 2.35)
            companion.update_settings(self.settings, {"galaxyXr": {"vrlinkExtraKeys": {"renderWidth": 3200}}})
            with self.assertRaisesRegex(ValueError, "Expert settings"):
                companion.dashboard_command(self.root, "--dashboard-save", ['{"renderWidth":3500}'])
            with self.assertRaises(ValueError):
                companion.dashboard_command(self.root, "--dashboard-save", ['{"10bit": 2}'])
        self.assertEqual(companion.read_object(pending), {"targetBandwidth": 240})

    def test_save_only_edited_fields(self):
        write_json(self.settings, {"galaxyXr": {"renderWidth": 3200, "streamQuality": "ultra"},
                                  "future": {"keep": [1, 2]}})
        companion.save_settings(self.settings, {"renderHeight": 3600})
        self.assertEqual(companion.read_object(self.settings),
                         {"galaxyXr": {"renderWidth": 3200, "streamQuality": "ultra", "renderHeight": 3600},
                          "future": {"keep": [1, 2]}})

    def test_image_settings_use_shared_color_fields(self):
        write_json(self.settings, {"streamFrame": {"enable": True, "gamma": 2.4, "future": 1},
                                  "linuxImageProcessing": {"future": 2}})
        self.assertEqual(companion.load_color_settings(self.settings),
                         {**companion.COLOR_DEFAULTS, "gamma": 2.4})
        changes = {"enabled": True, "brightness": 0.8, "contrastMidpoint": 45, "contrastLinear": True}
        companion.save_color_settings(self.settings, changes)
        self.assertEqual(companion.load_color_settings(self.settings),
                         {**companion.COLOR_DEFAULTS, "gamma": 2.4, **changes})
        saved = companion.read_object(self.settings)
        self.assertEqual(saved["linuxImageProcessing"], {"enabled": True, "future": 2})
        self.assertEqual(saved["streamFrame"],
                         {"enable": True, "gamma": 2.4, "future": 1, "brightness": 0.8,
                          "contrastMidpoint": 45, "contrastLinear": True})
        for key, value in (("brightness", True), ("vibrance", float("nan")), ("enabled", 1), ("gamma", 0)):
            with self.assertRaises(ValueError):
                companion.save_color_settings(self.settings, {key: value})
        self.assertEqual(companion.read_object(self.settings), saved)

    def test_bad_input_and_linked_file_are_preserved(self):
        write_json(self.settings, {"galaxyXr": {"renderWidth": 3200}})
        previous = self.settings.read_bytes()
        for value in (-1, 0, True, 9.5, 16385):
            with self.assertRaises(ValueError):
                companion.save_settings(self.settings, {"renderWidth": value})
        self.assertEqual(self.settings.read_bytes(), previous)
        self.settings.write_text("{ malformed", encoding="utf-8")
        with self.assertRaises(ValueError):
            companion.save_settings(self.settings, {"renderWidth": 3500})
        self.assertEqual(self.settings.read_text(), "{ malformed")
        other = self.root / "linked.json"
        write_json(other, {"untouched": True})
        self.settings.unlink()
        self.settings.symlink_to(other)
        with self.assertRaises(ValueError):
            companion.save_settings(self.settings, {"renderWidth": 3500})
        self.assertEqual(companion.read_object(other), {"untouched": True})

    def addon(self, root, name="GalaxyXRNative"):
        write_json(root / "driver.vrdrivermanifest", {"name": name})
        library = root / companion.DRIVER_LIBRARY
        library.parent.mkdir(parents=True)
        library.write_bytes(b"\x7fELF")
        return root

    def test_secure_registration_and_removal(self):
        steamvr = fake_steamvr(self.root)
        driver = self.addon(self.root / "Test Folder/GalaxyXRNative")
        existing = self.addon(self.root / "Lighthouse", "Other")
        self.assertEqual(steamvr, steamvr.resolve())
        write_json(self.registry, {"runtime": [str(steamvr)], "external_drivers": [str(existing)]})
        self.assertEqual(companion.detect_steamvr(self.registry, self.root), steamvr)
        companion.change_registration(steamvr, driver, self.registry, True, self.proc)
        companion.change_registration(steamvr, driver, self.registry, True, self.proc)
        self.assertEqual(companion.registry_paths(self.registry, "external_drivers"), [existing, driver])
        competing = self.addon(self.root / "another native package")
        with self.assertRaisesRegex(ValueError, "already registered"):
            companion.change_registration(steamvr, competing, self.registry, True, self.proc)
        companion.change_registration(steamvr, driver, self.registry, False, self.proc)
        self.assertEqual(companion.registry_paths(self.registry, "external_drivers"), [existing])

    def test_running_host_blocks_changes_and_maps_confirms_load(self):
        steamvr = fake_steamvr(self.root)
        driver = self.addon(self.root / "Test Folder/GalaxyXRNative")
        write_json(self.registry, {"runtime": [str(steamvr)]})
        process = self.proc / "77"
        process.mkdir()
        (process / "comm").write_text("vrserver\n")
        (process / "maps").write_text(f"123-456 r-xp 00000000 00:00 0 {driver / companion.DRIVER_LIBRARY}\n")
        with self.assertRaisesRegex(ValueError, "Close SteamVR"):
            companion.change_registration(steamvr, driver, self.registry, True, self.proc)
        processes = list(companion.steamvr_processes(self.proc))
        self.assertTrue(companion.driver_loaded(processes, driver / companion.DRIVER_LIBRARY))
        self.assertFalse(companion.driver_loaded(processes, self.root / companion.DRIVER_LIBRARY))

    def test_empty_valve_registry_list_is_null(self):
        write_json(self.registry, {"external_drivers": None})
        self.assertEqual(companion.registry_paths(self.registry, "external_drivers"), [])


def gtk_smoke(package):
    import gi

    gi.require_version("Gtk", "4.0")
    from gi.repository import GLib, Gtk

    def descendants(widget):
        yield widget
        child = widget.get_first_child()
        while child:
            yield from descendants(child)
            child = child.get_next_sibling()

    with TemporaryDirectory() as directory:
        home = Path(directory).resolve()
        steamvr = fake_steamvr(home)
        registry = home / "openvrpaths.vrpath"
        settings = home / ".config/GalaxyXR/CustomHeadset/settings.json"
        stream_settings = home / "steam-config/steamvr.vrsettings"
        write_json(registry, {"runtime": [str(steamvr)], "external_drivers": None,
                              "config": [str(stream_settings.parent)], "log": [str(home / "logs")]})
        write_json(settings, {"galaxyXr": {"unusedByLinux": True}})
        write_json(settings.with_name("linux-encoder-status.json"),
                   {"pid": 0, "codec": "HEVC", "luma_bits": 8, "chroma_bits": 8, "width": 1536,
                    "height": 6144, "rate_mode": 4, "average_bps": 200000000, "peak_bps": 250000000,
                    "keyframe_budget_bytes": 0})
        write_json(stream_settings, {"driver_vrlink": {"encodeWidth": 3072, "targetBandwidth": 200,
                                                        "recommendedBandwidthMbit": 250}})
        stream_log = home / "logs/driver_vrlink.txt"
        stream_log.parent.mkdir()
        stream_log.write_text("[VideoVulkan]    uWidth: 1536\n[VideoVulkan]    uHeight: 6144\n")
        original_run = Gtk.Application.run
        error = []
        step = 0

        def instrumented_run(app, argv):
            def interact():
                nonlocal step
                try:
                    window = app.get_active_window()
                    assert window is not None and window.get_title() == "Galaxy XR Companion"
                    widgets = list(descendants(window))
                    buttons = {widget.get_label(): widget for widget in widgets if isinstance(widget, Gtk.Button)}
                    if step == 0:
                        widths = [widget for widget in widgets if isinstance(widget, Gtk.SpinButton)]
                        assert [widget.get_value_as_int() for widget in widths[:2]] == [3552, 3840]
                        widths[0].set_value(3360)
                        buttons["Save settings"].emit("clicked")
                        assert companion.read_object(settings)["galaxyXr"] == {
                            "unusedByLinux": True, "renderWidth": 3360
                        }
                        toggles = {widget.get_label(): widget for widget in widgets
                                   if isinstance(widget, Gtk.CheckButton)}
                        labels = {widget.get_text(): widget for widget in widgets if isinstance(widget, Gtk.Label)}
                        assert any("1536 × 6144" in title and "3072 px" in title for title in labels)
                        assert any("HEVC" in title and "200 Mbit/s average, 250 Mbit/s peak" in title for title in labels)
                        if (package / "bin/linux64/galaxyxr-stream-settings").is_file():
                            target = labels["Target bitrate (Mbit/s)"].get_mnemonic_widget()
                            recommended = labels["Recommended bandwidth (Mbit/s)"].get_mnemonic_widget()
                            assert target.get_value_as_int() == 200 and recommended.get_value_as_int() == 250
                            target.set_value(240)
                            toggles["Request 10-bit encoding"].set_active(False)
                            buttons["Save for next SteamVR launch"].emit("clicked")
                            toggles["Use Steam Link sharpening"].set_active(True)
                            labels["Sharpening strength (%)"].get_mnemonic_widget().set_value(40)
                            buttons["Apply sharpening"].emit("clicked")
                            assert companion.read_object(stream_settings)["driver_vrlink"] == {
                                "encodeWidth": 3072, "targetBandwidth": 240, "recommendedBandwidthMbit": 250, "10bit": False,
                                "useSharpening": True, "sharpeningStrength": 0.4
                            }
                        if companion.color_assets_available(package):
                            toggles["Enable Vulkan image processing"].set_active(True)
                            toggles["Apply contrast in linear color space"].set_active(True)
                            labels["Brightness"].get_mnemonic_widget().set_value(0.75)
                            buttons["Save image settings"].emit("clicked")
                            saved = companion.load_color_settings(settings)
                            assert saved["enabled"] and saved["contrastLinear"] and saved["brightness"] == 0.75
                            buttons["Register Vulkan layer and copy launch options"].emit("clicked")
                            assert companion.color_layer_registered(package, companion.color_layer_manifest_path())
                            assert any(
                                isinstance(widget, Gtk.Label) and widget.get_text().startswith("Launch options copied.")
                                for widget in widgets)
                        assert buttons["Register add-on"].get_sensitive()
                        buttons["Register add-on"].emit("clicked")
                        step += 1
                    elif step == 1 and buttons["Remove registration"].get_sensitive():
                        assert companion.registry_paths(registry, "external_drivers") == [package]
                        buttons["Remove registration"].emit("clicked")
                        step += 1
                    elif step == 2 and buttons["Register add-on"].get_sensitive():
                        assert companion.registry_paths(registry, "external_drivers") == []
                        app.quit()
                        return False
                except Exception as failure:
                    error.append(failure)
                    app.quit()
                    return False
                return True

            def timed_out():
                error.append(RuntimeError("Timed out while using the Companion window"))
                app.quit()
                return False

            GLib.timeout_add(150, interact)
            GLib.timeout_add_seconds(8, timed_out)
            return original_run(app, argv)

        with mock.patch.dict(os.environ, {"HOME": str(home), "VR_PATHREG_OVERRIDE": str(registry),
                                          "XDG_DATA_HOME": str(home / ".local/share")}):
            with mock.patch.object(Gtk.Application, "run", instrumented_run):
                program = runpy.run_path(str(package / "galaxyxr-companion"))
                with mock.patch.dict(program["run_gui"].__globals__, {"steamvr_processes": lambda *args: iter(())}):
                    assert program["run_gui"]() == 0
        if error:
            raise error[0]
    print("GTK Companion saved render and packaged image settings and verified add-on registration")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--gtk":
        gtk_smoke(Path(sys.argv[2]).resolve())
    else:
        unittest.main()
