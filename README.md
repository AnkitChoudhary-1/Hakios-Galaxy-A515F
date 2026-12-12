# HakiOS for Samsung Galaxy A51

HakiOS is an experimental native port of iOS 16.5 to the Samsung Galaxy A51 (`SM-A515F`, Exynos 9611). Mu-Silicium UEFI and `xnuloader` boot a patched Darwin/XNU kernel and iOS userland on the phone. The port includes A51 device drivers and recovery-image build tools.

## Status on the phone

| Feature | Status | Device evidence |
| --- | --- | --- |
| Boot, display, and touch | Working in tested images | Recovery images boot to SpringBoard with working display and basic touchscreen navigation. |
| Home Screen | Working in tested images | Wallpaper, app icons, and dock icons render in tested images. |
| Built-in speaker | Working in Part 3 | The device owner confirmed audible speaker playback with `a51audio=4`. [Audio fix](https://github.com/AnkitChoudhary-1/Hakios-Galaxy-A515F/commit/f077b1a41a2b76a2efac5d078b158d199a0975d8) |
| UFS storage | Working in tested images | The port boots from UFS-backed APFS, and saved diagnostic archives can be read after returning to recovery. |
| GPU rendering and composition | Partial | Mesa Panfrost runs `backboardd` jobs on the Mali-G72. Some display work still uses the CPU, and frame pacing and UI effects need work. |
| Wi-Fi | Partial | Scanning finds nearby networks. Reliable association, network configuration, and reconnect are still pending. |
| Brightness | Partial | Software dimming is present. Reliable Control Center slider behavior and native panel brightness need device validation. |
| Safari browsing | Unresolved | Pages stalled during on-device testing. |
| Microphone, wired audio, and Bluetooth | Pending | These paths still need device validation. |
| Cellular, cameras, fingerprint, and NFC | Outside the current release scope | These features are unavailable in the tested port. |
| Apple services | Outside the current release scope | Features such as the App Store and iCloud are unavailable in the tested port. |

## Next milestone

Complete **GPU acceleration** for rendering and composition on the Arm Mali-G72 MP3.

- Verify GPU composition during Home Screen navigation, app transitions, and Control Center use.
- Validate IOSurface rendering through to scanout and measure frame pacing, dropped frames, and CPU readbacks.
- Fix blur and animation artifacts and verify smooth presentation at the panel's native refresh rate.

## Build and source layout

Rebuilding uses a Linux or WSL environment, the pinned XNU toolchain, and locally supplied iOS runtime and SDK files and A51 firmware. Device testing uses a prepared recovery image for the SM-A515F. [Public build guide](docs/PUBLIC-BUILD.md) | [Dependency pins](manifests/current-sources.json)

- A51 drivers and board configuration. [Device sources](platform/devices/a51)
- Darwin boot and iOS userland integration. [Loader](platform/xnuloader) | [Userland](platform/userland)
- Project plans, build tools, and validation records. [Roadmap](docs/ROADMAP.md) | [Scripts](scripts) | [Validation](validation)

## Licenses

See the license and attribution files for the terms that apply to each component. [License](LICENSE) | [Notices](NOTICE) | [Third-party licenses](THIRD_PARTY_LICENSES.md)
