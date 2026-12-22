<p align="center">
  <img src="android-app/src/main/res/mipmap-xxxhdpi/ic_launcher.png" width="128" alt="Machlator icon">
</p>

<h1 align="center">Machlator</h1>

<p align="center">
  Runs <b>native iOS games built for Apple silicon (arm64)</b> on Android phones with Snapdragon chips,<br>
  with no CPU emulation, no Wine and no virtual machine.
</p>

---

iPhone games for Apple silicon and Android phones both run arm64 code, so ilator loads the game's own Mach-O binaries
and runs them directly on the phone's CPU. Around them it provides only the part of iOS a game actually uses: the
Darwin system layer, the Objective-C runtime, the frameworks games call (Foundation, AppKit, GameController, IOKit,
CoreAudio and others) and **Metal on top of Vulkan**, with its own AIR → SPIR-V shader translator and a persistent
pipeline cache.

It is not a iOS emulator and not a virtual machine.

> **You need your own copy of each game, in its iOS version.** ilator contains no game files and never will.
> Do not open issues asking for them, and do not attach them anywhere.

## Status

Early development. Developed and tested on a single phone: **OPPO K13 Turbo Pro** (Snapdragon 8s Gen 4, Adreno 825,
Android 16, 12 GB RAM, not rooted). Expect crashes, graphical errors, long first starts while shaders compile, heat,
and changes between versions.

## Games

| Game | Engine | Status |
| --- | --- | --- |
| Pools | Unity | **Supported** |

"Supported" means the game is playable on the test phone; some features, such as online multiplayer, may not work.
"Experimental" means it starts but has known problems.

**CPU + GPU native:** the CPU code of every game here runs natively. Most iOS games draw with Metal, which ilator
translates to Vulkan.

Other arm64 iOS games may or may not start: there is no general compatibility yet. Reports with logs are welcome.

## Features
- **Games on a USB SSD or a memory card (experimental).** Add a game that
  is already on it. FAT, exFAT and NTFS drives are recognised, as far as the phone itself can mount them. If the drive
  is unplugged during a download, plug it back in and continue.
- **Upscaling and frame generation.** The game's own MetalFX upscaler runs as **AMD FSR 3.1** (the default),
  **Snapdragon GSR 2** or **AMD FSR 4 Lite** (on the GPU, or partly on the NPU of recent Snapdragon chips once you have
  downloaded Qualcomm's files on the Components page); output upscaling (FSR 1 or Snapdragon GSR 1) for games without it, and a render-resolution
  setting; **LSFG** frame generation using the shaders from *your own* `Lossless.dll` (Lossless Scaling). FSR 4 is
  experimental (Debug tab).
- **Per-game settings.** Upscaler, FPS limit, CPU cores and memory budget are kept per game.
- **Custom Vulkan drivers.** Install Mesa **Turnip** or Qualcomm driver packages (adrenotools `.zip`) from the launcher.
- **In-game overlay.** HUD (FPS, temperatures, CPU / GPU / RAM load) and live settings.
- English, Ukrainian and Russian interface.

## Requirements

**Phone**

- Android 12 or newer (API 31+), 64-bit ARM (arm64-v8a). No root needed.
- A Snapdragon SoC with an **Adreno 7xx or 8xx** GPU and Vulkan 1.3. Adreno 825 (Snapdragon 8s Gen 4) is the only
  tested GPU. Mali, Xclipse and PowerVR have not been tried and are not expected to work.
- RAM: 12 GB is the only tested size. 8 GB phones may run lighter games; big games can be closed by the system for
  lack of memory. What to turn on for that: [Phones with 8 or 12 GB of RAM](#phones-with-8-or-12-gb-of-ram).
- Free storage for the games, plus room for the shader cache (several GB for large games). The games can be on a USB
  drive or a memory card; the shader cache stays in the phone's own storage.

**GPU driver**

- Qualcomm's own driver works. Mesa Turnip builds can be installed per game from the launcher and are sometimes faster
  or fix rendering problems, sometimes the opposite. If a game misbehaves, try the other driver and say which one you
  used when you report it.

**Games** (yours)

- The **iOS** version of the game, with an arm64 (Apple silicon).
- A decrypted ipa.

## Logs and bug reports

Each start writes a log named `machlator_<date>.log` into the `logs` folder next to the game. The game's screen in the
launcher (the **Logs** tab) shows the latest log and can share it.

To report a bug, open an [issue](../../issues/new/choose) and attach:

- the game, its version;
- what you did and what happened;
- **the log file** of that start. It already names the ilator version, the phone, its processor, GPU and driver.

Never attach game files.

## Credits

ilator grew out of [Machlator](https://github.com/K1rAQu/Machlator), which runs MacOS games the same
way and was guided by [Machlator](https://github.com/K1rAQu/Machlator) (MIT). Most of the code is written by an
AI coding assistant (Claude by Anthropic) under the author's direction; every build is tested on a real phone.

## Licence

ilator's own code is released under the [MIT licence](LICENSE). The APK also contains third-party code under other
licences, among them the LSFG frame-generation engine (**GPL-3.0**), built as a separate library that is loaded only
when LSFG is on.

Because that library is inside it, **the APK as a whole is distributed under the terms of the GPL-3.0**. Its source is
this repository at the tag of the release, built with `tools/build_apk.py`; the libraries the build downloads are
named, with their versions and origins, in the notices. Machlator's own code stays available under the MIT licence on
its own.

[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists every component with its licence; the APK carries the same
texts.
