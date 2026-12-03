# Linux port review

## Suggested PR scope

Start with GalaxyXRNative device registration, shared identity and settings,
and the Linux Companion's restart-safe stream requests. The driver uses the
public OpenVR interfaces to extend an existing Galaxy XR Steam Link connection.
The desktop Companion can be built and installed without Vulkan or Cairo.
Use the existing Linux add-on commits and the shared settings commit as the
foundation. Review the optional Vulkan layer and dashboard separately if
upstream prefers smaller PRs.

The Linux Companion keeps the requested values, the queued edits, and the
encoder's observed parameters distinct. The stream helper owns only the
VRLink keys in its journal so restoring them preserves outside edits. The
desktop and dashboard use that same settings backend. The Vulkan layer is
explicitly enabled through SteamVR launch options.

## Verification and remaining work

| Area | Verified | Before claiming support |
|---|---|---|
| Linux driver | OpenVR fixture covers recognition, reconnect, profile selection, dimension requests and isolation from unrelated devices. A Fedora headset session confirmed Galaxy XR admission. | Run Linux build and fixture tests in upstream CI. Confirm the supported Steam Linux Runtime and distribution matrix. |
| Companion and packaging | Native helper tests cover queue application and restore. GTK tests cover the installed app and stream/image settings, and the Steam runtime launch hook applies a queued edit before launch. | Add a clean-user install and upgrade check to CI. Run the Windows portable build before merging the shared-code changes. |
| Vulkan diagnostics | RTX 3090 offscreen encodes reported both 8-bit and 10-bit HEVC profiles and matched configured rate targets. | Confirm a live Steam Link capture. The installed VRLink build has a 10-bit preference, and the headset still has to advertise support. Codec selection and keyframe-budget overrides lack a verified Linux VRLink setting. |
| Vulkan processing | A GPU fixture exercises command-state restoration and color output on the captured 1536×6144 path. A separate fixture verifies per-eye distortion profile math and shader output. | Verify color and sharpening in a headset A/B test. Resolve the live per-frame projection of the four foveated views before enabling distortion, and verify other formats and resolutions separately. |
| Dashboard | A manual launch in a connected SteamVR session uploaded the panel and SteamVR reported it visible. The tabbed build renders in previews and shares the tested settings backend. | Investigate the automatic launch exit and retest startup, controller interaction, and queued-save behavior in the headset. |

For Linux build, install and test commands, see [the Linux README](../GalaxyXRDriver/linux/README.md).
