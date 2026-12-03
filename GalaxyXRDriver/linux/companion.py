#!/usr/bin/env python3
"""Native GTK Companion for the Linux GalaxyXRNative SteamVR add-on."""

import fcntl
from gettext import gettext as t
import json
import math
import os
import re
import shlex
import shutil
import sys
from contextlib import contextmanager
from pathlib import Path
import subprocess
import tempfile
import threading


DRIVER_NAME = "GalaxyXRNative"
DRIVER_LIBRARY = Path("bin/linux64/driver_GalaxyXRNative.so")
VRPATHREG = Path("bin/linux64/vrpathreg")
DEFAULTS = {
    "nativeIdentity": True,
    "nativeInputProfile": True,
    "controllerBypass": False,
    "gameLinkLayout": False,
    "nativeResolution": True,
    "renderWidth": 3552,
    "renderHeight": 3840,
}


def read_object(path):
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}
    except ValueError as error:
        raise ValueError(t("Invalid JSON in {path}").format(path=path)) from error
    if not isinstance(data, dict):
        raise ValueError(t("Expected a JSON object in {path}").format(path=path))
    return data


def valid_value(key, value):
    if type(DEFAULTS[key]) is bool:
        return type(value) is bool
    return type(value) is int and 1 <= value <= 16384


def load_settings(path):
    data = read_object(path).get("galaxyXr", {})
    if not isinstance(data, dict):
        raise ValueError(t("The galaxyXr settings must be a JSON object."))
    values = DEFAULTS.copy()
    for key in DEFAULTS.keys() & data.keys():
        if not valid_value(key, data[key]):
            raise ValueError(t("Invalid value for {key} in {path}").format(key=key, path=path))
        values[key] = data[key]
    experts = data.get("vrlinkExtraKeys")
    has_expert_size = isinstance(experts, dict) and any(
        key in experts for key in ("renderWidth", "renderHeight", "overrideRenderWidth", "overrideRenderHeight")
    )
    return values, has_expert_size


def write_object_atomic(path, data):
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=path.parent, prefix=".settings-", delete=False
        ) as output:
            temporary = Path(output.name)
            json.dump(data, output, indent=2, ensure_ascii=False, allow_nan=False)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
        temporary.replace(path)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)



def update_settings(path, sections):
    if not any(sections.values()):
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    lock_fd = os.open(path.with_name(".companion-settings.lock"), os.O_CREAT | os.O_NOFOLLOW | os.O_WRONLY, 0o600)
    with os.fdopen(lock_fd, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if path.is_symlink():
            raise ValueError(t("Refusing to replace linked settings file: {path}").format(path=path))
        root = read_object(path)
        for section, changes in sections.items():
            if not changes:
                continue
            data = root.setdefault(section, {})
            if not isinstance(data, dict):
                raise ValueError(t("Expected a JSON object in {path}").format(path=path))
            data.update(changes)
        write_object_atomic(path, root)


def save_settings(path, changes):
    for key, value in changes.items():
        if key not in DEFAULTS or not valid_value(key, value):
            raise ValueError(t("Invalid Companion setting: {key}").format(key=key))
    update_settings(path, {"galaxyXr": changes})


def registry_path():
    override = os.environ.get("VR_PATHREG_OVERRIDE")
    if override:
        return Path(override).expanduser()
    config_dir = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
    return config_dir / "openvr" / "openvrpaths.vrpath"


def registry_paths(registry, key):
    data = read_object(registry).get(key, [])
    if data is None:
        return []  # OpenVR serializes an empty path list as JSON null.
    if not isinstance(data, list):
        raise ValueError(t("Invalid {key} paths in {registry}").format(key=key, registry=registry))
    return [Path(item).resolve() for item in data if isinstance(item, str) and Path(item).is_absolute()]


def detect_steamvr(registry, home):
    candidates = registry_paths(registry, "runtime")
    for steam in (home / ".local/share/Steam", home / ".steam/steam", home / ".steam/root"):
        candidates.append(steam / "steamapps/common/SteamVR")
    return next((path.resolve() for path in candidates if (path / VRPATHREG).is_file()), None)


def steamvr_processes(proc=Path("/proc")):
    for directory in proc.iterdir():
        if not directory.name.isdecimal():
            continue
        try:
            if directory.stat().st_uid != os.getuid():
                continue
            name = (directory / "comm").read_text().strip()
        except OSError:
            continue
        if name in {"vrserver", "vrmonitor", "vrcompositor"}:
            yield name, directory


def driver_loaded(processes, library):
    for name, process in processes:
        if name != "vrserver":
            continue
        try:
            with (process / "maps").open(encoding="utf-8", errors="replace") as mappings:
                for mapping in mappings:
                    fields = mapping.rstrip("\n").split(maxsplit=5)
                    if len(fields) == 6 and fields[5] == str(library):
                        return True
        except OSError:
            continue
    return False


def change_registration(steamvr, driver, registry, register, proc=Path("/proc")):
    driver = driver.resolve()
    registry = registry.resolve()
    registered = registry_paths(registry, "external_drivers")
    if (driver in registered) == register:
        return
    if next(steamvr_processes(proc), None):
        raise ValueError(t("Close SteamVR before changing add-on registration."))

    tool = steamvr.resolve() / VRPATHREG
    if not tool.is_file() or not os.access(tool, os.X_OK):
        raise ValueError(t("Choose the SteamVR installation containing bin/linux64/vrpathreg."))
    if register:
        if read_object(driver / "driver.vrdrivermanifest").get("name") != DRIVER_NAME:
            raise ValueError(t("This folder does not contain the packaged GalaxyXRNative add-on."))
        with (driver / DRIVER_LIBRARY).open("rb") as binary:
            if binary.read(4) != b"\x7fELF":
                raise ValueError(t("The packaged GalaxyXRNative library is not a Linux ELF binary."))
        for other in registered:
            if read_object(other / "driver.vrdrivermanifest").get("name") == DRIVER_NAME:
                raise ValueError(t("GalaxyXRNative is already registered from {path}. Remove that registration first.").format(path=other))

    env = dict(os.environ, VR_PATHREG_OVERRIDE=str(registry))
    existing_library_path = env.get("LD_LIBRARY_PATH")
    env["LD_LIBRARY_PATH"] = str(tool.parent)
    if existing_library_path:
        env["LD_LIBRARY_PATH"] += ":" + existing_library_path
    command = "adddriver" if register else "removedriver"
    result = subprocess.run(
        [str(tool), command, str(driver)], cwd=tool.parent, env=env,
        stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=15, check=False,
    )
    if result.returncode:
        details = result.stderr.strip() or result.stdout.strip()
        raise ValueError(details or t("SteamVR's registration tool exited with code {code}.").format(code=result.returncode))
    if (driver in registry_paths(registry, "external_drivers")) != register:
        raise ValueError(t("SteamVR's registration file did not reflect the requested change."))


STREAM_FIELDS = (
    ("encodeWidth", 1, 16384),
    ("streamFormatWidth", 1, 1536),
    ("targetBandwidth", 1, 1000),
    ("recommendedBandwidthMbit", 1, 1000),
)
STREAM_DEFAULTS = dict(zip((key for key, _, _ in STREAM_FIELDS), (1536, 1024, 200, 200)))
STREAM_DEFAULTS.update(automaticBandwidth=True, automaticStreamFormatWidth=True)
STREAM_DEFAULTS["10bit"] = True
STREAM_DEFAULTS.update(useSharpening=False, sharpeningStrength=0.2)
STREAM_LIMITS = {key: (minimum, maximum) for key, minimum, maximum in STREAM_FIELDS}
SETTINGS_DIR = Path(".config/GalaxyXR/CustomHeadset")


def stream_settings_path(registry):
    paths = registry_paths(registry, "config")
    if not paths:
        raise ValueError(t("SteamVR's configuration folder could not be found."))
    return paths[0] / "steamvr.vrsettings"


@contextmanager
def stream_settings_lock(journal):
    journal.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(journal.with_suffix(".lock"), os.O_CREAT | os.O_NOFOLLOW | os.O_WRONLY, 0o600)
    with os.fdopen(fd, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


def call_stream_helper(driver, registry, journal, action, args, proc):
    if next(steamvr_processes(proc), None):
        raise ValueError(t("Close SteamVR before applying stream settings."))
    settings = stream_settings_path(registry)
    helper = driver / "bin/linux64/galaxyxr-stream-settings"
    result = subprocess.run([str(helper), action, str(settings), str(journal), *args],
                            capture_output=True, text=True, timeout=5, check=False)
    if result.returncode:
        raise ValueError(result.stderr.strip())


def change_stream_settings(driver, registry, journal, values=None, proc=Path("/proc"), *, sharpening=None):
    action = "restore" if values is None else "apply"
    args = [] if values is None else [str(values[key]) for key, _, _ in STREAM_FIELDS[:3]]
    if sharpening is not None:
        enabled, strength = sharpening
        action = "sharpen"
        args = [str(int(enabled)), str(strength)]
    with stream_settings_lock(journal):
        call_stream_helper(driver, registry, journal, action, args, proc)


def pending_stream_path(journal):
    return journal.with_name("linux-stream-pending.json")


def saved_stream_requests(current):
    result = STREAM_DEFAULTS.copy()
    for key in result:
        value = current.get(key)
        if type(result[key]) is bool and type(value) is bool:
            result[key] = value
        elif type(result[key]) is int and type(value) in (float, int) and 0 < value < math.inf:
            result[key] = round(value)
        elif key == "sharpeningStrength" and type(value) in (float, int) and 0 <= value <= 1:
            result[key] = value
    return result


def read_pending_stream(path):
    if path.is_symlink():
        raise ValueError(t("Refusing to replace linked settings file: {path}").format(path=path))
    pending = read_object(path)
    validate_stream_requests(pending)
    return pending


def validate_stream_requests(changes):
    for key, value in changes.items():
        if key in STREAM_LIMITS:
            minimum, maximum = STREAM_LIMITS[key]
            valid = type(value) is int and minimum <= value <= maximum
        elif key == "sharpeningStrength":
            valid = type(value) in (int, float) and 0 <= value <= 1
        else:
            valid = type(STREAM_DEFAULTS.get(key)) is bool and type(value) is bool
        if not valid:
            raise ValueError(t("Invalid Companion setting: {key}").format(key=key))


def edit_stream_requests(driver, registry, journal, changes=None, proc=Path("/proc")):
    pending_path = pending_stream_path(journal)
    if changes is None and not pending_path.exists() and not pending_path.is_symlink():
        return False
    with stream_settings_lock(journal):
        pending = read_pending_stream(pending_path)
        if changes:
            validate_stream_requests(changes)
            pending.update(changes)
            write_object_atomic(pending_path, pending)
        if not pending:
            return False
        if next(steamvr_processes(proc), None):
            return True
        call_stream_helper(driver, registry, journal, "set", [json.dumps(pending)], proc)
        pending_path.unlink(missing_ok=True)
        return False


def before_steamvr(driver, registry, journal, command, proc=Path("/proc")):
    if edit_stream_requests(driver, registry, journal, proc=proc):
        raise ValueError(t("Close SteamVR before starting it with queued stream settings."))
    os.execvp(command[0], command)


def start_steamvr(driver, registry, journal, proc=Path("/proc")):
    if next(steamvr_processes(proc), None) or edit_stream_requests(driver, registry, journal, proc=proc):
        raise ValueError(t("Close SteamVR before starting it with queued stream settings."))
    user_launcher = Path.home() / ".local/bin/steam"
    launcher = str(user_launcher) if os.access(user_launcher, os.X_OK) else shutil.which("steam")
    if launcher is None:
        raise ValueError(t("Steam could not be found."))
    subprocess.Popen([launcher, "-applaunch", "250820"], stdin=subprocess.DEVNULL)


def stream_log_summary(registry):
    paths = registry_paths(registry, "log")
    if not paths:
        return None
    path = paths[0] / "driver_vrlink.txt"
    if not path.is_file():
        return None
    summary = {}
    width = None
    with path.open(encoding="utf-8", errors="replace") as log:
        for line in log:
            if "SVLHMDDriver::Activate:" in line:
                summary.clear()
                width = None
            if "[VideoVulkan]" in line:
                match = re.search(r"\bu(Width|Height):\s*(\d+)", line)
                if match and match[1] == "Width":
                    width = int(match[2])
                elif match and width is not None:
                    summary["surface"] = (width, int(match[2]))
                    width = None
                match = re.search(r"slice count:\s*(\d+)", line)
                if match:
                    summary["slices"] = int(match[1])
            match = re.search(r"Stream views (\d+)x(\d+), outer (\d+)x(\d+)", line)
            if match:
                summary["views"] = tuple(map(int, match.groups()))
            match = re.search(r"Client already configured for (\d+(?:\.\d+)?)", line)
            if match:
                summary["refresh"] = float(match[1])
            match = re.search(r"m_eChosenRateControlMode:\s*([124])\b", line)
            if match:
                summary["rate_control"] = int(match[1])
            match = re.search(r"\[ProblemAttribution\] (\d+) frames[, ]", line)
            if match and int(match[1]):
                late = re.search(r"\bDisplayedLate (\d+)", line)
                summary["sample"] = (int(match[1]), int(late[1]) if late else 0)
    return summary


def discard_pending_stream(journal):
    with stream_settings_lock(journal):
        pending_stream_path(journal).unlink(missing_ok=True)


def steam_launch_hook(package):
    return f"{shlex.quote(str(package / 'galaxyxr-companion'))} --before-steamvr %command%"


def run_gui():
    import gi

    gi.require_version("Gtk", "4.0")
    from gi.repository import Gio, GLib, Gtk

    driver = Path(__file__).resolve().parent
    settings_path = Path.home() / SETTINGS_DIR / "settings.json"
    registry = registry_path()
    app = Gtk.Application(application_id="com.sboys3.GalaxyXRCompanionLinux")

    def activate(application):
        if application.get_active_window():
            application.get_active_window().present()
            return
        window = Gtk.ApplicationWindow(application=application, title=t("Galaxy XR Companion"))
        window.set_default_size(590, 470)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
        box.set_margin_start(20)
        box.set_margin_end(20)
        box.set_margin_top(20)
        box.set_margin_bottom(20)
        scroller = Gtk.ScrolledWindow()
        scroller.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        scroller.set_child(box)
        window.set_child(scroller)

        def label(text):
            return Gtk.Label(label=text, xalign=0, wrap=True)

        def heading(text):
            title = label(text)
            title.add_css_class("heading")
            box.append(title)

        heading(t("SteamVR add-on"))
        folder_row = Gtk.Box(spacing=8)
        folder = Gtk.Entry(hexpand=True, placeholder_text=t("SteamVR installation folder"))
        folder.set_tooltip_text(t("Choose the folder containing bin/linux64/vrpathreg."))
        browse = Gtk.Button(label=t("Browse…"))
        folder_row.append(folder)
        folder_row.append(browse)
        box.append(folder_row)
        status = label("")
        box.append(status)
        buttons = Gtk.Box(spacing=8)
        register = Gtk.Button(label=t("Register add-on"))
        remove = Gtk.Button(label=t("Remove registration"))
        refresh = Gtk.Button(label=t("Refresh"))
        for button in (register, remove, refresh):
            buttons.append(button)
        box.append(buttons)
        box.append(Gtk.Separator())

        heading(t("Galaxy XR driver settings"))
        controls = {}
        for key, title in (
            ("nativeIdentity", t("Show Samsung Galaxy XR identity")),
            ("nativeInputProfile", t("Use native Galaxy XR input profiles")),
            ("controllerBypass", t("Leave Galaxy XR controller overrides off")),
            ("gameLinkLayout", t("Use Game Link controller bindings")),
            ("nativeResolution", t("Request a custom SteamVR render size")),
        ):
            controls[key] = Gtk.CheckButton(label=title)
            box.append(controls[key])
        controls["gameLinkLayout"].set_tooltip_text(
            t("Uses Samsung's controller input profile. Requires a SteamVR restart."))
        dimensions = Gtk.Box(spacing=8)
        for key, title in (("renderWidth", t("Width")), ("renderHeight", t("Height"))):
            text = label(title)
            spin = Gtk.SpinButton.new_with_range(1, 16384, 1)
            spin.set_numeric(True)
            text.set_mnemonic_widget(spin)
            controls[key] = spin
            dimensions.append(text)
            dimensions.append(spin)
        dimensions.append(label(t("pixels per eye")))
        box.append(dimensions)
        hint = label(t("Settings changes require a SteamVR restart."))
        hint.add_css_class("dim-label")
        box.append(hint)
        save = Gtk.Button(label=t("Save settings"), halign=Gtk.Align.START)
        reload_settings = Gtk.Button(label=t("Reload saved settings"))
        reset = Gtk.Button(label=t("Load defaults"))
        settings_buttons = Gtk.Box(spacing=8)
        for button in (save, reload_settings, reset):
            settings_buttons.append(button)
        box.append(settings_buttons)
        notice = label("")
        notice.set_selectable(True)
        box.append(notice)
        box.append(Gtk.Separator())
        heading(t("Steam Link stream settings"))
        stream_controls = {}
        for (key, minimum, maximum), title in zip(STREAM_FIELDS, (
                t("Encode width request (pixels)"), t("Transport view width (pixels)"),
                t("Target bitrate (Mbit/s)"), t("Recommended bandwidth (Mbit/s)"))):
            row = Gtk.Box(spacing=8)
            field_label = label(title)
            row.append(field_label)
            spin = Gtk.SpinButton.new_with_range(minimum, maximum, 1)
            spin.set_numeric(True)
            field_label.set_mnemonic_widget(spin)
            stream_controls[key] = spin
            row.append(spin)
            box.append(row)
        for key, title in (("automaticBandwidth", t("Automatic bitrate")),
                           ("automaticStreamFormatWidth", t("Automatic transport width"))):
            switch = Gtk.CheckButton(label=title)
            stream_controls[key] = switch
            box.append(switch)
        stream_note = label(t("These settings apply to Steam Link on this PC. Requires a SteamVR restart."))
        box.append(stream_note)
        stream_diagnostics = label("")
        stream_diagnostics.set_selectable(True)
        box.append(stream_diagnostics)
        apply_stream = Gtk.Button(label=t("Save for next SteamVR launch"))
        restore_stream = Gtk.Button(label=t("Restore previous stream settings"))
        launch_stream = Gtk.Button(label=t("Start SteamVR"))
        stream_buttons = Gtk.Box(spacing=8)
        stream_buttons.append(apply_stream)
        stream_buttons.append(launch_stream)
        box.append(stream_buttons)
        stream_tools = Gtk.Box(spacing=8)
        discard_stream = Gtk.Button(label=t("Discard queued settings"))
        copy_hook = Gtk.Button(label=t("Copy Steam launch hook"))
        for button in (restore_stream, discard_stream, copy_hook):
            stream_tools.append(button)
        box.append(stream_tools)
        stream_notice = label("")
        box.append(stream_notice)
        sharpen_enabled = Gtk.CheckButton(label=t("Use Steam Link sharpening"))
        box.append(sharpen_enabled)
        sharpen_row = Gtk.Box(spacing=8)
        sharpen_label = label(t("Sharpening strength (%)"))
        sharpen_strength = Gtk.SpinButton.new_with_range(0, 100, 1)
        sharpen_strength.set_numeric(True)
        sharpen_label.set_mnemonic_widget(sharpen_strength)
        sharpen_row.append(sharpen_label)
        sharpen_row.append(sharpen_strength)
        box.append(sharpen_row)
        apply_sharpen = Gtk.Button(label=t("Apply sharpening"), halign=Gtk.Align.START)
        box.append(apply_sharpen)
        stream_original = None

        def refresh_stream(*_):
            nonlocal stream_original
            try:
                current = read_object(stream_settings_path(registry)).get("driver_vrlink", {})
                if not isinstance(current, dict):
                    raise ValueError(t("Steam Link settings must be a JSON object."))
                saved = saved_stream_requests(current)
                pending = read_pending_stream(pending_stream_path(journal))
                for key, control in stream_controls.items():
                    value = pending.get(key, saved[key])
                    if isinstance(control, Gtk.CheckButton):
                        control.set_active(value)
                    else:
                        control.set_value(value)
                stream_original = stream_form()
                sharpen_enabled.set_active(pending.get("useSharpening", saved["useSharpening"]))
                strength = pending.get("sharpeningStrength", saved["sharpeningStrength"])
                sharpen_strength.set_value(round(strength * 100) if type(strength) in (int, float) and 0 <= strength <= 1 else 20)
                summary = stream_log_summary(registry) or {}
                parts = [t("Saved SteamVR requests: {encode} px encode width, {transport} px transport width, {target} Mbit/s target, {recommended} Mbit/s recommended.").format(
                    encode=saved["encodeWidth"], transport=saved["streamFormatWidth"],
                    target=saved["targetBandwidth"], recommended=saved["recommendedBandwidthMbit"])]
                if pending:
                    parts.append(t("Changes queued. After closing SteamVR, start it here or use the Steam launch hook."))
                if "surface" in summary:
                    width, height = summary["surface"]
                    parts.append(t("Last logged encoder surface: {width} × {height}").format(width=width, height=height))
                if "views" in summary:
                    w, h, ow, oh = summary["views"]
                    parts.append(t("Last logged views: inner {w} × {h}, outer {ow} × {oh}").format(w=w, h=h, ow=ow, oh=oh))
                if "slices" in summary:
                    parts.append(t("Encoder slices: {slices}").format(slices=summary["slices"]))
                if "rate_control" in summary:
                    modes = {1: t("Disabled"), 2: t("CBR"), 4: t("VBR")}
                    parts.append(t("Encoder rate control: {mode}").format(mode=modes[summary["rate_control"]]))
                if "refresh" in summary:
                    parts.append(t("Headset refresh: {hz:.2f} Hz").format(hz=summary["refresh"]))
                if "sample" in summary:
                    frames, late = summary["sample"]
                    parts.append(t("Last nonempty log sample: {frames} frames, {late} late").format(frames=frames, late=late))
                stream_diagnostics.set_text("\n".join(parts))
                enabled = not any(steamvr_processes())
                apply_stream.set_sensitive(True)
                apply_sharpen.set_sensitive(enabled)
                restore_stream.set_sensitive(enabled and not pending and journal.is_file())
                discard_stream.set_sensitive(bool(pending))
            except (OSError, ValueError) as error:
                stream_original = None
                stream_diagnostics.set_text(str(error))
                apply_stream.set_sensitive(False)
                apply_sharpen.set_sensitive(False)
                restore_stream.set_sensitive(False)
                discard_stream.set_sensitive(False)

        def stream_form():
            return {key: control.get_active() if isinstance(control, Gtk.CheckButton) else control.get_value_as_int()
                    for key, control in stream_controls.items()}

        def edit_stream(*_):
            if stream_original is None:
                return
            changes = {key: value for key, value in stream_form().items() if stream_original[key] != value}
            if not changes:
                stream_notice.set_text(t("No settings changed."))
                return
            try:
                queued = edit_stream_requests(driver, registry, journal, changes)
                stream_notice.set_text(t("Changes queued for the next SteamVR launch.") if queued
                                       else t("Stream settings saved. Start SteamVR to use them."))
                refresh_stream()
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                stream_notice.set_text(str(error))

        journal = settings_path.with_name("linux-stream-changes.json")

        def stream_action(action, message, *_):
            try:
                action()
                refresh_stream()
                stream_notice.set_text(message)
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                stream_notice.set_text(str(error))

        def discard_pending():
            discard_pending_stream(journal)

        def copy_launch_hook(*_):
            window.get_clipboard().set(steam_launch_hook(driver))
            stream_notice.set_text(t("Launch hook copied. In SteamVR’s Steam launch options, replace the single %command% with the copied text."))

        def edit_sharpen(*_):
            try:
                change_stream_settings(driver, registry, journal,
                    sharpening=(sharpen_enabled.get_active(), sharpen_strength.get_value_as_int()))
                stream_notice.set_text(t("Sharpening settings saved. Start SteamVR to use them."))
                refresh_stream()
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                stream_notice.set_text(str(error))

        apply_stream.connect("clicked", edit_stream)
        launch_stream.connect("clicked", lambda *_: stream_action(
            lambda: start_steamvr(driver, registry, journal), t("SteamVR launch requested.")))
        apply_sharpen.connect("clicked", edit_sharpen)
        restore_stream.connect("clicked", lambda *_: stream_action(
            lambda: change_stream_settings(driver, registry, journal), t("Previous stream settings restored.")))
        discard_stream.connect("clicked", lambda *_: stream_action(discard_pending, t("Queued settings discarded.")))
        copy_hook.connect("clicked", copy_launch_hook)
        refresh.connect("clicked", refresh_stream)

        original = None
        expert_size = False
        busy = False

        def notify(message):
            notice.set_text(message)

        def refresh_status(*_):
            try:
                processes = list(steamvr_processes())
                registered = driver in registry_paths(registry, "external_drivers")
                loaded = driver_loaded(processes, driver / DRIVER_LIBRARY)
                description = [(t("Registered") if registered else t("Unregistered")),
                               (t("SteamVR running") if processes else t("SteamVR closed"))]
                if loaded:
                    description.append(t("driver loaded"))
                elif registered and processes:
                    description.append(t("driver load unconfirmed"))
                status.set_text(" · ".join(description))
                register.set_sensitive(not busy and not processes and not registered and bool(folder.get_text().strip()))
                remove.set_sensitive(not busy and not processes and registered and bool(folder.get_text().strip()))
            except (OSError, ValueError) as error:
                status.set_text(str(error))
                register.set_sensitive(False)
                remove.set_sensitive(False)

        def select_folder(*_):
            dialog = Gtk.FileChooserNative.new(
                t("Select your SteamVR folder"), window, Gtk.FileChooserAction.SELECT_FOLDER, t("Select"), t("Cancel")
            )
            current = folder.get_text().strip()
            if current and Path(current).is_dir():
                dialog.set_current_folder(Gio.File.new_for_path(current))

            def response(chooser, result):
                if result == Gtk.ResponseType.ACCEPT:
                    selected = chooser.get_file()
                    if selected and selected.get_path():
                        folder.set_text(selected.get_path())
                chooser.destroy()

            dialog.connect("response", response)
            dialog.show()

        def update_registration(register_driver):
            nonlocal busy
            target = Path(folder.get_text().strip()).expanduser()
            if not target.is_absolute():
                notify(t("Choose an absolute SteamVR folder path."))
                return
            busy = True
            notify(t("Updating SteamVR add-on registration…"))
            refresh_status()

            def finish(message):
                nonlocal busy
                busy = False
                notify(message)
                refresh_status()

            def worker():
                try:
                    change_registration(target, driver, registry, register_driver)
                    message = t("Add-on registered. Start SteamVR to load it.") if register_driver else t("Registration removed.")
                except (OSError, ValueError, subprocess.SubprocessError) as error:
                    message = str(error)
                GLib.idle_add(finish, message)

            threading.Thread(target=worker, daemon=True).start()

        def save_clicked(*_):
            nonlocal original
            if original is None:
                return
            current = {
                key: control.get_active() if type(DEFAULTS[key]) is bool else control.get_value_as_int()
                for key, control in controls.items()
            }
            changes = {key: value for key, value in current.items() if value != original[key]}
            try:
                save_settings(settings_path, changes)
                original = current
                notify(t("Settings saved. Restart SteamVR to apply them.") if changes else t("No settings changed."))
            except (OSError, ValueError) as error:
                notify(str(error))

        try:
            detected = detect_steamvr(registry, Path.home())
            if detected:
                folder.set_text(str(detected))
        except (OSError, ValueError):
            # The add-on status reports the registry problem. Settings remain independently editable.
            pass
        def size_sensitivity(*_):
            dimensions.set_sensitive(original is not None and not expert_size
                                     and controls["nativeResolution"].get_active())

        def controller_sensitivity(*_):
            controls["gameLinkLayout"].set_sensitive(
                original is not None and not controls["controllerBypass"].get_active())

        def show_settings(values):
            for key, value in values.items():
                if type(value) is bool:
                    controls[key].set_active(value)
                else:
                    controls[key].set_value(value)

        def reload_clicked(*_):
            nonlocal original, expert_size
            try:
                original, expert_size = load_settings(settings_path)
                show_settings(original)
                notify("")
            except (OSError, ValueError) as error:
                original = None
                notify(str(error))
            save.set_sensitive(original is not None)
            reset.set_sensitive(original is not None)
            controls["nativeResolution"].set_sensitive(original is not None and not expert_size)
            hint.set_text(t("Steam Link’s expert render dimensions take precedence over these fields.")
                          if expert_size else t("Settings changes require a SteamVR restart."))
            size_sensitivity()
            controller_sensitivity()

        def reset_clicked(*_):
            if original is None:
                return
            values = DEFAULTS.copy()
            if expert_size:
                for key in ("nativeResolution", "renderWidth", "renderHeight"):
                    values[key] = original[key]
            show_settings(values)
            notify(t("Defaults loaded into the form. Save settings to apply them."))

        controls["nativeResolution"].connect("toggled", size_sensitivity)
        controls["controllerBypass"].connect("toggled", controller_sensitivity)
        reload_settings.connect("clicked", reload_clicked)
        reset.connect("clicked", reset_clicked)
        reload_clicked()
        folder.connect("changed", refresh_status)
        browse.connect("clicked", select_folder)
        register.connect("clicked", lambda *_: update_registration(True))
        remove.connect("clicked", lambda *_: update_registration(False))
        refresh.connect("clicked", refresh_status)
        save.connect("clicked", save_clicked)
        refresh_status()
        refresh_stream()
        window.present()

    app.connect("activate", activate)
    return app.run(None)


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "--before-steamvr":
        try:
            before_steamvr(Path(__file__).resolve().parent, registry_path(),
                Path.home() / SETTINGS_DIR / "linux-stream-changes.json", sys.argv[2:])
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            raise SystemExit(str(error)) from error
    try:
        raise SystemExit(run_gui())
    except (ImportError, ValueError) as error:
        raise SystemExit(t("Can’t start Galaxy XR Companion. Install Python GObject and GTK 4. {error}").format(error=error)) from error
