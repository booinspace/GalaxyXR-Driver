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


COLOR_LAYER_NAME = "VK_LAYER_GALAXYXR_image_trace"
COLOR_LIBRARY = Path("bin/linux64/libgalaxyxr_vulkan_trace.so")
COLOR_SHADER = Path("bin/linux64/galaxyxr-vrlink-color.spv")
# Same units, defaults, and editable ranges as the shared StreamFrame settings.
COLOR_FIELDS = {
    "brightness": (1.0, 0.01, 4, 0.05, 2),
    "saturation": (50, 0, 100, 1, 0),
    "vibrance": (0, -100, 100, 1, 0),
    "contrast": (50, 0, 100, 1, 0),
    "contrastMidpoint": (50, 0, 100, 1, 0),
    "gamma": (2.2, 0.5, 10, 0.01, 2),
}
COLOR_DEFAULTS = {"enabled": False, "contrastLinear": False,
                  **{key: spec[0] for key, spec in COLOR_FIELDS.items()}}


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


def valid_color_value(key, value):
    if key not in COLOR_DEFAULTS:
        return False
    if key not in COLOR_FIELDS:
        return type(value) is bool
    _, minimum, maximum, _, _ = COLOR_FIELDS[key]
    return type(value) in (int, float) and minimum <= value <= maximum


def load_color_settings(path):
    root = read_object(path)
    switches = root.get("linuxImageProcessing", {})
    stream = root.get("streamFrame", {})
    if not isinstance(stream, dict) or not isinstance(switches, dict):
        raise ValueError(t("Expected a JSON object in {path}").format(path=path))
    values = {key: (switches if key == "enabled" else stream).get(key, default)
              for key, default in COLOR_DEFAULTS.items()}
    for key, value in values.items():
        if not valid_color_value(key, value):
            raise ValueError(t("Invalid value for {key} in {path}").format(key=key, path=path))
    return values


def save_color_settings(path, changes):
    for key, value in changes.items():
        if not valid_color_value(key, value):
            raise ValueError(t("Invalid Companion setting: {key}").format(key=key))
    switches = {key: value for key, value in changes.items() if key == "enabled"}
    stream = {key: value for key, value in changes.items() if key != "enabled"}
    update_settings(path, {"linuxImageProcessing": switches, "streamFrame": stream})


def color_layer_manifest_path():
    data_root = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    return data_root / "vulkan/explicit_layer.d/VkLayer_GalaxyXR_image_trace.json"


def color_assets_available(driver):
    return all((driver / asset).is_file() for asset in (COLOR_LIBRARY, COLOR_SHADER))


def color_layer_config(driver):
    return {"file_format_version": "1.2.0",
            "layer": {"name": COLOR_LAYER_NAME, "type": "GLOBAL",
                      "library_path": str(driver / COLOR_LIBRARY),
                      "api_version": "1.3.0", "implementation_version": "1",
                      "description": "Galaxy XR Vulkan image processing"}}


def color_layer_registered(driver, manifest):
    if manifest.is_symlink():
        return False
    try:
        return read_object(manifest) == color_layer_config(driver)
    except (OSError, ValueError):
        return False


def register_color_layer(driver, manifest):
    if not (driver / COLOR_LIBRARY).is_file():
        raise ValueError(t("This package does not contain the Galaxy XR Vulkan layer."))
    if color_layer_registered(driver, manifest):
        return
    if manifest.exists() or manifest.is_symlink():
        raise ValueError(t("A different Galaxy XR Vulkan layer is already registered at {path}.").format(path=manifest))
    manifest.parent.mkdir(parents=True, exist_ok=True)
    # Reserve the filename without overwriting another package's registration.
    fd = os.open(manifest, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as file:
            json.dump(color_layer_config(driver), file, indent=2)
            file.write("\n")
    except BaseException:
        manifest.unlink(missing_ok=True)
        raise


def encoder_snapshot_path():
    return Path.home() / SETTINGS_DIR / "linux-encoder-status.json"


def vulkan_launch_options(driver, *, color=False):
    output = shlex.quote(str(encoder_snapshot_path()))
    shader = f"GXR_VULKAN_COLOR_SHADER={shlex.quote(str(driver / COLOR_SHADER))} " if color else ""
    return (f"GXR_VULKAN_TRACE_PROCESS=disabled GXR_VULKAN_ENCODER_STATUS={output} {shader}"
            f"VK_INSTANCE_LAYERS={COLOR_LAYER_NAME}${{VK_INSTANCE_LAYERS:+:$VK_INSTANCE_LAYERS}} %command%")


def encoder_status(path, proc=Path("/proc")):
    status = read_object(path)
    if status.get("codec") not in ("H.264", "HEVC", "AV1"):
        return None, False
    if any(type(status.get(key)) is not int or status[key] < 0 for key in (
            "pid", "luma_bits", "chroma_bits", "width", "height", "rate_mode",
            "average_bps", "peak_bps", "keyframe_budget_bytes")):
        return None, False
    process = proc / str(status["pid"])
    try:
        live = process.stat().st_uid == os.getuid() and (process / "comm").read_text().strip() == "vrserver"
    except OSError:
        live = False
    return status, live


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


def dashboard_command(package, action, arguments):
    registry = registry_path()
    journal = Path.home() / SETTINGS_DIR / "linux-stream-changes.json"
    settings_path = journal.with_name("settings.json")
    if action == "--dashboard-save" and len(arguments) == 1:
        changes = json.loads(arguments[0])
        if not isinstance(changes, dict) or not changes:
            raise ValueError(t("Invalid dashboard stream settings."))
        if changes.keys() <= DEFAULTS.keys():
            if changes.keys() & {"nativeResolution", "renderWidth", "renderHeight"} and load_settings(settings_path)[1]:
                raise ValueError(t("Expert settings control the SteamVR render size."))
            save_settings(settings_path, changes)
        elif changes.keys() <= COLOR_DEFAULTS.keys():
            save_color_settings(settings_path, changes)
        elif changes.keys() <= STREAM_DEFAULTS.keys():
            return {"queued": edit_stream_requests(package, registry, journal, changes)}
        else:
            raise ValueError(t("Invalid dashboard stream settings."))
        return {"queued": False}
    if action == "--dashboard-action" and len(arguments) == 1:
        operation = json.loads(arguments[0])
        if operation == "discard":
            discard_pending_stream(journal)
            return {"message": t("Queued settings discarded.")}
        if operation == "desktop":
            subprocess.Popen([str(package / "galaxyxr-companion")], stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
            return {"message": t("Desktop Companion opened.")}
        if operation == "startup":
            options = steam_launch_hook(package)
        elif operation in ("color", "encoder"):
            if operation == "color" and not color_assets_available(package):
                raise ValueError(t("Vulkan image processing is unavailable in this package."))
            register_color_layer(package, color_layer_manifest_path())
            encoder_snapshot_path().parent.mkdir(parents=True, exist_ok=True)
            options = vulkan_launch_options(package, color=operation == "color")
        else:
            raise ValueError(t("Invalid dashboard command."))
        copy_dashboard_text(options)
        return {"message": t("Launch options copied to the desktop clipboard.")}
    if action not in ("--dashboard-status", "--dashboard-debug") or arguments:
        raise ValueError(t("Invalid dashboard command."))
    current = read_object(stream_settings_path(registry)).get("driver_vrlink", {})
    if not isinstance(current, dict):
        raise ValueError(t("Steam Link settings must be a JSON object."))
    pending = read_pending_stream(pending_stream_path(journal))
    snapshot, live = encoder_status(encoder_snapshot_path())
    driver, expert = load_settings(settings_path)
    color = load_color_settings(settings_path)
    manifest = color_layer_manifest_path()
    runtimes = registry_paths(registry, "runtime")
    registered = registry_paths(registry, "external_drivers")
    return {"requests": {**driver, **color, **saved_stream_requests(current), **pending}, "pending": bool(pending),
            "limits": {**STREAM_LIMITS, "renderWidth": (1, 16384), "renderHeight": (1, 16384),
                       "sharpeningStrength": (0, 1),
                       **{key: spec[1:3] for key, spec in COLOR_FIELDS.items()}},
            "defaults": {**DEFAULTS, **COLOR_DEFAULTS, "useSharpening": False, "sharpeningStrength": 0.2},
            "expert": expert, "encoder": snapshot, "current_session": live,
            "summary": (stream_log_summary(registry) or {}) if action == "--dashboard-debug" else {},
            "runtime": str(runtimes[0]) if runtimes else "",
            "driver_registered": any(read_object(path / "driver.vrdrivermanifest").get("name") == DRIVER_NAME
                                     for path in registered),
            "layer_registered": color_layer_registered(package, manifest),
            "layer_loaded": driver_loaded(steamvr_processes(), package / COLOR_LIBRARY),
            "color_available": color_assets_available(package)}


def discard_pending_stream(journal):
    with stream_settings_lock(journal):
        pending_stream_path(journal).unlink(missing_ok=True)


def steam_launch_hook(package):
    return f"{shlex.quote(str(package / 'galaxyxr-companion'))} --before-steamvr %command%"


def copy_dashboard_text(value):
    environment = dict(os.environ)
    if not environment.get("WAYLAND_DISPLAY") and environment.get("XDG_RUNTIME_DIR"):
        runtime = Path(environment["XDG_RUNTIME_DIR"])
        sockets = [p for p in runtime.glob("wayland-*") if p.is_socket()]
        if len(sockets) == 1:
            environment["WAYLAND_DISPLAY"] = sockets[0].name
    for command in (["wl-copy"], ["xclip", "-selection", "clipboard"]):
        if not shutil.which(command[0]):
            continue
        try:
            result = subprocess.run(command, input=value, text=True, env=environment, timeout=3,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except (OSError, subprocess.TimeoutExpired):
            continue
        if result.returncode == 0:
            return
    raise ValueError(t("The desktop clipboard is unavailable. Use the desktop Companion to copy launch options."))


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
                           ("automaticStreamFormatWidth", t("Automatic transport width")),
                           ("10bit", t("Request 10-bit encoding"))):
            switch = Gtk.CheckButton(label=title)
            if key == "10bit":
                switch.set_tooltip_text(t("VRLink must also detect 10-bit support on the headset and GPU. Check the captured encoder after reconnecting."))
            stream_controls[key] = switch
            box.append(switch)
        stream_note = label(t("These settings apply to Steam Link on this PC. Requires a SteamVR restart."))
        box.append(stream_note)
        stream_diagnostics = label("")
        stream_diagnostics.set_selectable(True)
        box.append(stream_diagnostics)
        encoder_diagnostics = label("")
        encoder_diagnostics.set_selectable(True)
        box.append(encoder_diagnostics)
        copy_encoder = Gtk.Button(label=t("Copy encoder diagnostics launch options"), halign=Gtk.Align.START)
        box.append(copy_encoder)
        dashboard = driver / "bin/linux64/galaxyxr-dashboard"
        enable_dashboard = Gtk.Button(label=t("Enable SteamVR dashboard panel"), halign=Gtk.Align.START)
        if dashboard.is_file():
            box.append(enable_dashboard)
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

        def refresh_encoder(*_):
            try:
                status, live = encoder_status(encoder_snapshot_path())
                if status is None:
                    encoder_diagnostics.set_text(t("No Vulkan encoder capture yet. Use the diagnostics launch options and connect the headset."))
                    return
                heading_text = t("This SteamVR session’s encoder") if live else t("Last captured Vulkan encoder")
                parts = [heading_text, t("{codec} · {luma}-bit luma · {chroma}-bit chroma · {width} × {height}").format(
                    codec=status["codec"], luma=status["luma_bits"], chroma=status["chroma_bits"],
                    width=status["width"], height=status["height"])]
                if status["average_bps"] and status["peak_bps"]:
                    parts.append(t("Vulkan rate targets: {average:g} Mbit/s average, {peak:g} Mbit/s peak").format(
                        average=status["average_bps"] / 1e6, peak=status["peak_bps"] / 1e6))
                else:
                    parts.append(t("Vulkan provided no single-layer average or peak rate target."))
                if status["keyframe_budget_bytes"]:
                    parts.append(t("Vulkan keyframe budget: {size} bytes").format(size=status["keyframe_budget_bytes"]))
                encoder_diagnostics.set_text("\n".join(parts))
            except (OSError, ValueError) as error:
                encoder_diagnostics.set_text(str(error))

        def refresh_encoder_periodically():
            refresh_encoder()
            return GLib.SOURCE_CONTINUE

        def stop_encoder_refresh(*_):
            GLib.source_remove(encoder_watch)
            return False

        def copy_encoder_options(*_):
            try:
                register_color_layer(driver, color_layer_manifest_path())
                encoder_snapshot_path().parent.mkdir(parents=True, exist_ok=True)
                window.get_clipboard().set(vulkan_launch_options(driver))
                stream_notice.set_text(t("Diagnostics launch options copied. Add them to SteamVR’s Steam launch options."))
            except (OSError, ValueError) as error:
                stream_notice.set_text(str(error))

        def register_dashboard(*_):
            try:
                result = subprocess.run([str(dashboard), "--register"], capture_output=True, text=True, timeout=8)
                if result.returncode:
                    raise ValueError(result.stderr.strip() or t("SteamVR dashboard registration failed. Open SteamVR and try again."))
                subprocess.Popen([str(dashboard)], stdin=subprocess.DEVNULL, start_new_session=True)
                stream_notice.set_text(t("Galaxy XR Companion is available in the SteamVR dashboard."))
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                stream_notice.set_text(str(error))

        def refresh_stream(*_):
            nonlocal stream_original
            refresh_encoder()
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
        copy_encoder.connect("clicked", copy_encoder_options)
        copy_encoder.set_sensitive((driver / COLOR_LIBRARY).is_file())
        enable_dashboard.connect("clicked", register_dashboard)
        encoder_watch = GLib.timeout_add_seconds(2, refresh_encoder_periodically)
        window.connect("close-request", stop_encoder_refresh)
        refresh.connect("clicked", refresh_stream)

        box.append(Gtk.Separator())
        heading(t("Vulkan image processing"))
        layer_manifest = color_layer_manifest_path()
        color_enabled = Gtk.CheckButton(label=t("Enable Vulkan image processing"))
        box.append(color_enabled)
        color_controls = {}
        color_rows = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        box.append(color_rows)
        for key, title in (("brightness", t("Brightness")), ("saturation", t("Saturation")),
                           ("vibrance", t("Vibrance")), ("contrast", t("Contrast")),
                           ("contrastMidpoint", t("Contrast midpoint")), ("gamma", t("Gamma"))):
            _, minimum, maximum, step, digits = COLOR_FIELDS[key]
            row = Gtk.Box(spacing=8)
            field_label = label(title)
            spin = Gtk.SpinButton.new_with_range(minimum, maximum, step)
            spin.set_digits(digits)
            spin.set_numeric(True)
            field_label.set_mnemonic_widget(spin)
            color_controls[key] = spin
            row.append(field_label)
            row.append(spin)
            color_rows.append(row)
        linear = Gtk.CheckButton(label=t("Apply contrast in linear color space"))
        color_rows.append(linear)
        box.append(label(t("Affects the composited Steam Link image, including overlays. Requires a SteamVR restart.")))
        color_status = label("")
        box.append(color_status)
        color_notice = label("")
        box.append(color_notice)
        color_buttons = Gtk.Box(spacing=8)
        save_color = Gtk.Button(label=t("Save image settings"))
        reset_color = Gtk.Button(label=t("Load image defaults"))
        setup_color = Gtk.Button(label=t("Register Vulkan layer and copy launch options"))
        for button in (save_color, reset_color, setup_color):
            color_buttons.append(button)
        box.append(color_buttons)
        color_original = None

        def refresh_color_status(*_):
            if not color_assets_available(driver):
                color_status.set_text(t("Vulkan image processing is unavailable in this package."))
                setup_color.set_sensitive(False)
                return
            setup_color.set_sensitive(True)
            if driver_loaded(steamvr_processes(), driver / COLOR_LIBRARY):
                color_status.set_text(t("Vulkan layer loaded in SteamVR."))
            elif color_layer_registered(driver, layer_manifest):
                color_status.set_text(t("Vulkan layer registered. Use the launch options to load it in SteamVR."))
            else:
                color_status.set_text(t("Vulkan layer registration is required."))

        def color_sensitivity(*_):
            available = color_original is not None and color_assets_available(driver)
            color_enabled.set_sensitive(available)
            color_rows.set_sensitive(available and color_enabled.get_active())
            save_color.set_sensitive(available)
            reset_color.set_sensitive(available)

        def show_color(values):
            color_enabled.set_active(values["enabled"])
            linear.set_active(values["contrastLinear"])
            for key, control in color_controls.items():
                control.set_value(values[key])

        def reload_color(*_):
            nonlocal color_original
            try:
                color_original = load_color_settings(settings_path)
                show_color(color_original)
                color_notice.set_text("")
            except (OSError, ValueError) as error:
                color_original = None
                color_notice.set_text(str(error))
            color_sensitivity()

        def save_color_clicked(*_):
            nonlocal color_original
            if color_original is None:
                return
            current = {"enabled": color_enabled.get_active(), "contrastLinear": linear.get_active(),
                       **{key: control.get_value() for key, control in color_controls.items()}}
            changes = {key: value for key, value in current.items() if value != color_original[key]}
            try:
                save_color_settings(settings_path, changes)
                color_original = current
                color_notice.set_text(t("Settings saved. Restart SteamVR to apply them.") if changes
                                      else t("No settings changed."))
            except (OSError, ValueError) as error:
                color_notice.set_text(str(error))

        def setup_color_clicked(*_):
            try:
                register_color_layer(driver, layer_manifest)
                encoder_snapshot_path().parent.mkdir(parents=True, exist_ok=True)
                window.get_clipboard().set(vulkan_launch_options(driver, color=True))
                color_notice.set_text(t("Launch options copied. Add them to SteamVR’s Steam launch options, preserving any options you already use."))
            except (OSError, ValueError) as error:
                color_notice.set_text(str(error))
            refresh_color_status()

        color_enabled.connect("toggled", color_sensitivity)
        save_color.connect("clicked", save_color_clicked)
        reset_color.connect("clicked", lambda *_: show_color(COLOR_DEFAULTS))
        setup_color.connect("clicked", setup_color_clicked)
        reload_settings.connect("clicked", reload_color)
        refresh.connect("clicked", refresh_color_status)
        reload_color()
        refresh_color_status()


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
    if len(sys.argv) > 1 and sys.argv[1] in ("--dashboard-status", "--dashboard-debug",
                                            "--dashboard-save", "--dashboard-action"):
        try:
            print(json.dumps(dashboard_command(Path(__file__).resolve().parent, sys.argv[1], sys.argv[2:])))
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            print(json.dumps({"error": str(error)}))
            raise SystemExit(1) from error
        raise SystemExit(0)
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
