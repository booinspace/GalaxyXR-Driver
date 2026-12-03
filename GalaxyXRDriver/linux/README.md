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

### Experimental Vulkan color pass

If the Vulkan development files and `glslc` are available, the Linux test
build compiles the Vulkan color shader and runs it on a compute-capable
device. The fixture uploads two eye layers to storage images, applies color
adjustments, then reads both layers back to check the pixels and alpha.
Run `ctest --test-dir "$build_dir" -R galaxyxr_vulkan_color -V` to see the GPU.

The tests allocate their own linear RGBA images. One test replays the
captured VRLink resource and command pattern, runs the in-place RGBA16F
pass on a real image, and verifies the original compute state is restored.
Live timing and color still need a headset run.

### Per-eye distortion development

The Linux test build compiles `distort_eye.comp` and verifies a different
correction for each eye. It accepts existing `streamFrameDistortionProfile`
JSON exports and uses the shared radial curves, lens centers and dense
displacement maps. Each dispatch reads and writes a separate eye image.
Run `ctest --test-dir "$build_dir" -R galaxyxr_vulkan_distortion -V`.

The live headset capture showed a full-size startup render, followed by
steady-state foveated rendering. SteamVR labels each left or right inner or
outer pass. Each resolves to its own 1536×1536 image before VRLink packs them
for encoding. The live path still needs the per-frame projection that maps
each view to full-eye coordinates so the warp stays consistent across the
inner and outer views.

The Linux build provides an explicit Vulkan layer at
`$build_dir/trace/VkLayer_GalaxyXR_image_trace.json`. To capture, start a
fresh Vulkan process with `VK_ADD_LAYER_PATH` pointing to the absolute
`trace` directory and `VK_INSTANCE_LAYERS=VK_LAYER_GALAXYXR_image_trace`.
If the Steam Linux Runtime defines `VK_LAYER_PATH`, prepend the trace
directory to that variable inside the runtime instead of using `VK_ADD_LAYER_PATH`.
Set `GXR_VULKAN_TRACE_PROCESS=vrserver` to log only SteamVR's server and
`GXR_VULKAN_TRACE_FILE` to an absolute output path. Without a file path the
layer writes to stderr. The layer records image and view metadata, descriptor
bindings, dispatches, barriers, queue submissions, and encoder input views.
With image processing disabled, the layer observes commands without changing
them. It captures no pixels and stops logging after 12,000 records per process.
Use a short startup capture, then remove the launch options before taking
performance measurements.

For stereo geometry diagnostics, set `GXR_VULKAN_TRACE_PROCESS=stereo` and
`GXR_VULKAN_TRACE_DIRECTORY` to an existing absolute directory. These variables
and the layer activation must reach both SteamVR launchers. The layer writes
`vrserver.log` and `vrcompositor.log`, with an additional limit of 12,000
geometry records each. The capture records framebuffers, graphics pipeline
shaders, descriptor offsets and image-sharing metadata.

For an experimental color run, also set `GXR_VULKAN_COLOR_SHADER` to the
absolute path of `galaxyxr-vrlink-color.spv` from the build directory. In
`vrserver` the layer only inserts the pass if it sees the captured
1536×6144 RGBA16F composite, the compute write-to-read image barrier, and
the subsequent dispatch with the two YUV plane views. Set one or more of
the following before starting SteamVR:

| Variable | Range | Neutral |
|---|---|---|
| `GXR_VULKAN_COLOR_BRIGHTNESS` | 0–4 | 1 |
| `GXR_VULKAN_COLOR_SATURATION` | 0–2 | 1 |
| `GXR_VULKAN_COLOR_CONTRAST` | 0–2 | 1 |
| `GXR_VULKAN_COLOR_GAMMA` | 0.5–10 | 2.2 |
| `GXR_VULKAN_COLOR_VIBRANCE` | −1–1 | 0 |

The settings are fixed for the process. The pass changes the composited
stream, including overlays present in that image. The trace logs the point
where the first matching color dispatch was recorded.

## Try the driver in SteamVR

First verify your patched Steam Link app already connects to SteamVR on the
Linux PC. Unpack the driver so `driver.vrdrivermanifest`, `resources` and
`bin/linux64/driver_GalaxyXRNative.so` share the same root.

### Linux Companion

On Fedora, install `python3-gobject` and `gtk4` if they are missing. Run
`./galaxyxr-companion` from the unpacked folder, or install it for your account
from the repository root:

```sh
build_dir=../builds/GalaxyXR-Driver/build/linux-desktop
cmake -S GalaxyXRDriver -B "$build_dir" -DCMAKE_BUILD_TYPE=Release -DGXR_INSTALL_DESKTOP=ON
cmake --build "$build_dir" --parallel
cmake --install "$build_dir" --prefix "$HOME/.local"
```

Open **Galaxy XR Companion** from the app menu. The install places a
`.desktop` entry under `~/.local/share/applications` and installs a separate
Companion bundle under `~/.local/share/galaxyxr-companion`.
SteamVR driver registration is managed separately from the app menu install.

The Companion looks for native SteamVR in the OpenVR registry and standard Steam library locations.
For a custom library, use **Browse** to select the SteamVR folder containing
`bin/linux64/vrpathreg`.

With SteamVR closed, click **Register add-on**. Start SteamVR and enable
**GalaxyXRNative** under **Manage Add-ons** if needed. If **CustomHeadsetOpenVR**
is enabled, turn it off before using GalaxyXRNative. **Refresh** shows SteamVR
process and driver-load status. **Remove registration** unregisters this
package and keeps the files and settings available.

The Companion edits identity, native input profiles, controller bypass and
render size. **Use Game Link controller bindings** selects the shipped Samsung
input profile for physical Galaxy XR controllers. Controller bypass takes
precedence. This option changes bindings only. **Reload saved settings** discards edits in the form and reads
the file again. **Load defaults** fills the form with the default values,
preserving render settings controlled by expert overrides. Click **Save settings**, then restart SteamVR. The app uses GTK
and ships with English strings.

### Vulkan image controls

In **Vulkan image processing**, enable processing, set brightness, saturation,
vibrance, gamma, contrast and its midpoint, and choose whether contrast runs in
linear color space. Click **Save image settings**. The Companion writes the
Linux enable switch and the shared `streamFrame` color settings to
`~/.config/GalaxyXR/CustomHeadset/settings.json`. **Load image defaults** fills
the form with neutral values and turns processing off. Save to apply the reset.

For the first setup, click **Register Vulkan layer and copy launch options**.
Paste the options into SteamVR's Launch Options in Steam, preserving any
existing environment settings and using a single `%command%` placeholder.
The layer reads the file on the next SteamVR launch. Use **Refresh** to check
whether SteamVR loaded the layer. The pass applies to the composited Steam Link
image, including overlays, when VRLink uses the supported 1536×6144 RGBA16F
composite and conversion path. Other paths render without the pass.

### Stream controls and diagnostics

**Save for next SteamVR launch** saves the fields you edited. The Companion
shows encode width, transport view width, target bitrate, recommended
bandwidth, and the two automatic switches separately. The saved values come
from SteamVR's host-wide `driver_vrlink` section in `steamvr.vrsettings`.
VRLink can choose different encode dimensions and bitrate at session startup.
Render dimensions and headset refresh rate are independent of these settings.

If SteamVR is running, edits are queued. Close SteamVR and click **Start
SteamVR** in the Companion to apply the queue before launch. To use Steam's
Launch button instead, click **Copy Steam launch hook** and replace the single
`%command%` in SteamVR's Steam launch options with the copied text. This
preserves existing options around the command. **Discard queued settings**
clears edits that have yet to be applied.

**Apply sharpening** requests VRLink's own Vulkan sharpening through
`useSharpening` and `sharpeningStrength` in the same section. It saves only
the sharpening fields. Close SteamVR before applying the change.

**Restore previous stream settings** restores settings that still match the
Companion's last write, leaving edits from SteamVR or other tools intact.
Use **Refresh** to compare the configured requests with the reported encoder
surface, inner and outer views, slice count, rate control, headset refresh and frame
sample. The log readout can show a prior session. The configured bitrate is
a request. The stereo trace can record the Vulkan Video codec, profile bit
depth and average and peak rate-control values when VRLink submits them.

### Encoder capture

Click **Copy encoder diagnostics launch options** and add the copied options
to SteamVR's Steam launch options using one `%command%` placeholder. Preserve
any existing environment settings and Companion startup hook. The Vulkan
image-processing launch options include encoder diagnostics as well.
Restart SteamVR and connect the headset. The Companion displays the codec,
luma and chroma bit depths, coded size and the submitted Vulkan rate-control
targets. The readout refreshes while the Companion is open and labels a
capture from a previous SteamVR process. Average and peak targets are
encoder configuration values in Mbit/s. They do not measure network traffic.

**Request 10-bit encoding** writes VRLink's `10bit` preference for next
launch. The headset must also advertise 10-bit capability. Vulkan encoder
selection is currently automatic on this build. The `reqEncMode` setting
selects transport encryption behavior. The capture displays an I-frame size
budget when VRLink submits one through Vulkan Video.

### SteamVR dashboard

The Linux build includes a dashboard overlay when the Cairo development
package is present. On Fedora the build dependency is `cairo-devel`.
With SteamVR running, open the desktop Companion and select **Enable SteamVR
dashboard panel** once. SteamVR registers **Galaxy XR Companion** and launches
it automatically on future starts.

Open **Galaxy XR Companion** from the SteamVR dashboard. **Driver Settings**
covers identity, controller profiles and render dimensions. **Image Settings**
covers Vulkan color adjustments and Steam Link sharpening. **Encoder** covers
width, bitrate, automatic modes and the 10-bit request. **Debug** displays
the last encoder capture and VRLink log data. **Setup** reports registration
and copies launch options to the desktop clipboard.

Click a number to enter an exact value, then save the tab. Driver and color
preferences use the same files as the desktop Companion. Encoder and
sharpening requests use the same queue. On the next start, launch SteamVR
through the desktop Companion or its Steam launch hook to apply the queue.

Run the Vulkan fixture with GPU timestamps to measure the standalone color pass
on a 1536×6144 image and the warp on two 3552×3840 eye images.

```sh
"$build_dir/galaxyxr_vulkan_color_test" "$build_dir/galaxyxr-color-pass-rgba16f.spv" \
  benchmark-color "$build_dir/galaxyxr-vrlink-color.spv" "$build_dir/color-fixture.json"
"$build_dir/galaxyxr_vulkan_color_test" "$build_dir/galaxyxr-distort-eye.spv" \
  benchmark-distortion GalaxyXRDriver/tests/fixtures/stream-frame-distortion.json
```

This measures dispatch and barrier time on an offscreen image. Stream
latency and sharpening cost require matching headset captures.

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

Live Fedora sessions confirmed the headset is admitted through VRLink and the
driver issues the render-size request. The fixture covers property routing and
controller bindings. Trigger and pose corrections, advanced encoder overrides
and the LinkFT face receiver remain Windows-only.
