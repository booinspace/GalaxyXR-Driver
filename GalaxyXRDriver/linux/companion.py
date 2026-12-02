#!/usr/bin/env python3
"""Native GTK Companion for the Linux GalaxyXRNative SteamVR add-on."""

import fcntl
from gettext import gettext as t
import json
import os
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


def save_settings(path, changes):
    for key, value in changes.items():
        if key not in DEFAULTS or not valid_value(key, value):
            raise ValueError(t("Invalid Companion setting: {key}").format(key=key))
    if not changes:
        return

    path.parent.mkdir(parents=True, exist_ok=True)
    lock_fd = os.open(path.with_name(".companion-settings.lock"), os.O_CREAT | os.O_NOFOLLOW | os.O_WRONLY, 0o600)
    with os.fdopen(lock_fd, "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if path.is_symlink():
            raise ValueError(t("Refusing to replace linked settings file: {path}").format(path=path))
        root = read_object(path)
        data = root.setdefault("galaxyXr", {})
        if not isinstance(data, dict):
            raise ValueError(t("The galaxyXr settings must be a JSON object."))
        data.update(changes)
        temporary = None
        try:
            with tempfile.NamedTemporaryFile(
                mode="w", encoding="utf-8", dir=path.parent, prefix=".settings-", delete=False
            ) as output:
                temporary = Path(output.name)
                json.dump(root, output, indent=2, ensure_ascii=False, allow_nan=False)
                output.write("\n")
                output.flush()
                os.fsync(output.fileno())
            temporary.replace(path)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)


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


def run_gui():
    import gi

    gi.require_version("Gtk", "4.0")
    from gi.repository import Gio, GLib, Gtk

    driver = Path(__file__).resolve().parent
    settings_path = Path.home() / ".config/GalaxyXR/CustomHeadset/settings.json"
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
            ("nativeResolution", t("Request a custom SteamVR render size")),
        ):
            controls[key] = Gtk.CheckButton(label=title)
            box.append(controls[key])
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
        box.append(save)
        notice = label("")
        notice.set_selectable(True)
        box.append(notice)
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
        try:
            original, expert_size = load_settings(settings_path)
            for key, value in original.items():
                if type(value) is bool:
                    controls[key].set_active(value)
                else:
                    controls[key].set_value(value)
            if expert_size:
                hint.set_text(t("Steam Link’s expert render dimensions take precedence over these fields."))
                controls["nativeResolution"].set_sensitive(False)
        except (OSError, ValueError) as error:
            notify(str(error))
            save.set_sensitive(original is not None)

        def size_sensitivity(*_):
            dimensions.set_sensitive(original is not None and not expert_size
                                     and controls["nativeResolution"].get_active())

        controls["nativeResolution"].connect("toggled", size_sensitivity)
        size_sensitivity()
        folder.connect("changed", refresh_status)
        browse.connect("clicked", select_folder)
        register.connect("clicked", lambda *_: update_registration(True))
        remove.connect("clicked", lambda *_: update_registration(False))
        refresh.connect("clicked", refresh_status)
        save.connect("clicked", save_clicked)
        refresh_status()
        window.present()

    app.connect("activate", activate)
    return app.run(None)


if __name__ == "__main__":
    try:
        raise SystemExit(run_gui())
    except (ImportError, ValueError) as error:
        raise SystemExit(t("Can’t start Galaxy XR Companion. Install Python GObject and GTK 4. {error}").format(error=error)) from error
