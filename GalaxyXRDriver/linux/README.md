# Galaxy XR Companion for Linux SteamVR

The Linux x86-64 driver extends an existing VRLink connection to a Galaxy XR.
It looks for the original `xrvst2ue` model on a headset owned by Valve’s
`vrlink` driver. Once that headset is connected, the companion requests the
configured per-eye render size, sets Samsung Galaxy XR identity, and points the
headset and its physical Galaxy XR controllers at the included input resources.
SteamVR remains the compositor and the streamer. Index controllers, Lighthouse
trackers, and native hands keep their own bindings.

## Build and test

From the repository root on Linux x86-64 with CMake and a C++17 compiler:

```sh
build_dir=../builds/GalaxyXR-Driver/build/linux
package_dir=../builds/GalaxyXR-Driver/output/GalaxyXRNative-Linux-x86_64
cmake -S GalaxyXRDriver -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$build_dir" --parallel
ctest --test-dir "$build_dir" --output-on-failure
cmake --install "$build_dir" --prefix "$(realpath -m "$package_dir")"
```

The test loads the actual Linux `.so` and supplies a fixture for the SteamVR
driver interfaces. It checks default and custom dimensions, disconnect and
reconnect, and isolation from other headsets, hands, controllers and trackers.

## Try the driver in SteamVR

First verify your patched Steam Link app already connects to SteamVR on the
Linux PC. Unpack the driver so `driver.vrdrivermanifest`, `resources` and
`bin/linux64/driver_GalaxyXRNative.so` share the same root.

### Linux Companion

On Fedora, install `python3-gobject` and `gtk4` if they are missing. Run
`./galaxyxr-companion` from the unpacked folder. The Companion looks for
native SteamVR in the OpenVR registry and standard Steam library locations.
For a custom library, use **Browse** to select the SteamVR folder containing
`bin/linux64/vrpathreg`.

With SteamVR closed, click **Register add-on**. Start SteamVR and enable
**GalaxyXRNative** under **Manage Add-ons** if needed. If **CustomHeadsetOpenVR**
is enabled, turn it off before using GalaxyXRNative. **Refresh** shows SteamVR
process and driver-load status. **Remove registration** unregisters this
package and keeps the files and settings available.

The Companion edits identity, native input profiles, controller bypass and
render size. Click **Save settings**, then restart SteamVR. The app uses GTK
and ships with English strings.

### Terminal setup

With SteamVR closed, run its Linux `vrpathreg` binary with
`adddriver /absolute/path/to/driver-root`. To unregister it, run
`vrpathreg removedriver /absolute/path/to/driver-root` with SteamVR closed.

The driver reads the existing `galaxyXr` keys from
`~/.config/GalaxyXR/CustomHeadset/settings.json`. Defaults are **3552 × 3840
per eye**, native identity and native input profile. Set `nativeResolution`
to `false` to leave the size to VRLink, or set `renderWidth` and
`renderHeight` to request a different size. An explicit expert render override
under `vrlinkExtraKeys` leaves both dimensions to VRLink. Settings changes
require a SteamVR restart.

After connecting, look in `vrserver.txt` for **Admitted original xrvst2ue
headset from VRLink** and check the resolution reported by SteamVR at 100%
render scale. The log reports the size the driver requested. The SteamVR UI
shows what SteamVR actually uses. Test the active input bindings and reconnect
with your Index controllers and trackers powered on.

This build covers headset identity, the render recommendation and native
input resources. D3D11 shaders, encoder hooks, trigger and pose corrections,
and the LinkFT face receiver require separate work.
The fixture establishes the driver's behavior against the OpenVR interfaces.
A live Fedora and Galaxy XR session is still needed to verify VRLink admission,
the compositor’s effective resolution and controller bindings.
