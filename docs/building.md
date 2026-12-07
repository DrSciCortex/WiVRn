# Building

# Server (PC)

## Compile

From your checkout directory
```bash
cmake -B build-server . -GNinja -DWIVRN_BUILD_CLIENT=OFF -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-server
```

By default, all encoders are enabled. It is possible to disable them at build time with the following options:
```
-DWIVRN_USE_NVENC=OFF
-DWIVRN_USE_VAAPI=OFF
-DWIVRN_USE_VULKAN_ENCODE=OFF
-DWIVRN_USE_X264=OFF
```

wivrnctl is an optional tool enabled by default and the only part that requires libsystemd/libelogind.
It can be disabled with
```
-DWIVRN_USE_WIVRNCTL=OFF
```

Lighthouse driver support for use with lighthouse-tracked devices
```
-DWIVRN_FEATURE_STEAMVR_LIGHTHOUSE=ON
```

For a few dependencies it is possible to select system or embedded versions, check `WIVRN_USE_SYSTEM_xxx` in case you are missing dependencies.

For more advanced options, check [CMakeLists.txt](../CMakeLists.txt).

For the Flatpak, see [flatpak](flatpak.md).

## Windows server with CyberFinger

Use an x64 Visual Studio developer shell with CMake, Ninja and vcpkg. Set
`VCPKG_ROOT` to a bootstrapped vcpkg checkout. With the Windows-capable
CyberFinger_SteamVR sources in a sibling checkout, run from WiVRn in PowerShell

```powershell
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DWIVRN_BUILD_DASHBOARD=ON `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  "-DWIVRN_CYBERFINGER_DIR=$((Resolve-Path ../CyberFinger_SteamVR).Path)"
cmake --build build-win --target wivrn-server openxr_wivrn wivrn-dashboard
```

Start `build-win/server/wivrn-dashboard.exe` to launch the server. **Enable pairing**
displays a PIN for a new headset. **Show console** displays the server log and retains
errors after the session exits. Closing the dashboard stops the server it launched.
For a portable Quest test bundle, place `quest-lan.json` beside the dashboard.
Use **App on connect** to choose a startup game or select **Choose in headset**
to connect without starting one. With a headset connected, select a row and
click **Launch**, or double-click the row. In the VR overlay, open **Start**
to launch from the same library.

Use **Add app…** to save a name, executable path and optional launch arguments.
Select an existing app and click **Edit…** to change its settings. Both launchers
use the saved arguments on the next launch. Reopen **Start** in VR to see changes
to the list. Entries are saved in `%LOCALAPPDATA%\WiVRn\apps`. The dashboard
imports the previous **Browse…** entry, including its arguments. Both selectors
use local Steam or registered artwork when available, or the executable icon.

WiVRn discovers Unity and
Unreal games with recognizable OpenXR installations in the local Steam libraries.
It also reads SteamVR's VR game list and registered application manifests,
including non-Steam shortcuts. It prefers a detected native OpenXR executable,
honors the arguments and working directory of registered executables, and passes
Steam VR launch URLs to Steam. When a Steam URL entry has custom arguments,
WiVRn starts it through Steam with those arguments. OpenVR games require an OpenVR-to-OpenXR runtime
to stream through WiVRn. A Steam-launched game uses Steam's runtime environment.
Directly launched executables inherit this server's OpenXR runtime.
The dashboard remembers the startup selection for the next connection.
**Server configuration** uses the configured application,
and **HelloXR (test)** is available if the sample is installed beside the dashboard.

The **Video encoder** list shows the H.264, HEVC and AV1 encoders that produce a
test frame on each AMD GPU. **Automatic** follows the connected headset's codec
preference order among the available hardware encoders. A manual choice must
also be supported by the headset. The dashboard remembers the choice for future
sessions. **Server configuration** uses the JSON settings, and **CPU · H.264 (x264)**
selects software encoding. The AMD backend uses 8-bit NV12 and stages frames
through system memory before submitting them to the driver's AMF hardware encoder.
Run `wivrn-server.exe --list-amf-encoders` to inspect the probe output.

The server and its OpenXR runtime are in `build-win/server`. For a Quest on Wi-Fi,
set `listen-address` in `%APPDATA%\wivrn\config.json` to the PC's LAN IP address.
Start `build-win/server/wivrn-server.exe --pairing`, connect to that address in
the matching WiVRn headset app and enter the PIN shown by the server. To launch
an OpenXR application when the headset connects, append `-- app.exe` and its arguments.

Enable hand tracking on the Quest. Put the Touch controllers down and start the
Windows CyberFinger Bridge in **VR Mode (BLE→WiVRn)**. The bridge's Skeleton tab
shows WiVRn's hands. Check each trigger and stick in the application, then pick up
a Touch controller to check handover. Closing the bridge releases the CyberFinger
inputs after the driver's timeout. SteamVR's CyberFinger driver uses the same
local UDP ports, so close SteamVR for this test.

The virtual headset in `agent` already sends hand joints and Touch controller
inputs. Physical CyberFingers use the same WiVRn controller device, with optical
tracking from the headset and buttons, stick and IMU reports from the bridge.

With the default CyberFinger mapping, tap and release either black **ST/SE**
button to send Touch X/A (Resonite's dash). Holding it for 800 ms invokes the
configured long-press action. Left pink toggles the headset's WiVRn Settings
while streaming. Right pink follows the bridge's mute or FluxAction setting.

### Preview an application's scene depth

The Windows OpenXR runtime accepts `XR_KHR_composition_layer_depth`. A renderer
or mod can chain an `XrCompositionLayerDepthInfoKHR` to each projection view at
`xrEndFrame`. Supply the matching depth swapchain subimage, normalized depth
range, and clip distances in metres for each eye.

To inspect the result with a 26.11 headset client, start the dashboard from
PowerShell with the preview enabled in its environment.

```powershell
$env:WIVRN_PREVIEW_SCENE_DEPTH = '1'
& .\build-win\server\wivrn-dashboard.exe
```

For frames containing one stereo projection layer with depth in both eyes, the
server displays depth as grayscale in the video stream. Near surfaces appear
bright and distant surfaces dark, with intensity `1 / (1 + distance_in_metres)`
before video encoding. Other layer configurations display their regular color.
To return to color, close the dashboard, remove the environment variable with
`Remove-Item Env:WIVRN_PREVIEW_SCENE_DEPTH`, and relaunch it.

## Profiling / tracing build

To build the server with Perfetto tracing for local profiling, use the `server-tracing` preset (it is the `server` preset plus `WIVRN_USE_PERFETTO=ON`):

```bash
cmake --preset server-tracing
cmake --build build-server-tracing
```

This requires the Perfetto amalgamated SDK installed where CMake looks for it (`/usr/share/perfetto/sdk/perfetto.{h,cc}`, override with `-DPERFETTO_SDK_DIR=<dir>`). Tracing is gated at runtime by the `WIVRN_TRACING` env var, so a tracing-enabled build has no cost until you set it.

To also instrument Monado under the same switch, use the `server-tracing-monado` preset (adds `WIVRN_TRACE_MONADO=ON`); this requires [percetto](https://github.com/olvaffe/percetto/) to be discoverable at configure time.

See [profiling](profiling.md) for how to run the server with tracing and capture/analyse traces.

# Dashboard

The WiVRn dashboard requires Qt6, Kirigami, and the WiVRn server.

## Compile

From your checkout directory, compile both the server and the dashboard:
```bash
cmake -B build-dashboard . -GNinja -DWIVRN_BUILD_CLIENT=OFF -DWIVRN_BUILD_SERVER=ON -DWIVRN_BUILD_DASHBOARD=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-dashboard
```

See [Server](#server-pc) for the server compile options.

# Client (headset)

#### Build dependencies
As Arch package names: git pkgconf glslang cmake jdk17-openjdk librsvg cli11 ktx-software-bin ([AUR](https://aur.archlinux.org/packages/ktx-software-bin))

OpenSSL build dependencies are also needed, as described [here](https://github.com/openssl/openssl/blob/master/INSTALL.md#prerequisites), in particular perl 5.

#### Android environment
Download [sdkmanager](https://developer.android.com/tools/sdkmanager) commandline tool and extract it to any directory.
Create your `ANDROID_HOME` directory, for instance `~/Android`.

Review and accept the licenses with
```bash
sdkmanager --sdk_root="${HOME}/Android" --licenses
```

Install the correct cmake version with
```bash
sdkmanager --install "cmake;3.31.5"
```

#### Apk signing
Your device may refuse to install an unsigned apk, so you must create signing keys before building the client
```
# Create key, then enter the password and other information that the tool asks for
keytool -genkey -v -keystore ks.keystore -alias default_key -keyalg RSA -keysize 2048 -validity 10000

# Substitute your password that you entered in the command above instead of YOUR_PASSWORD
echo signingKeyPassword="YOUR_PASSWORD" > gradle.properties
```
Once you have generated the keys, the apk will be automatically signed at build time

#### Client build
From the main directory.
```bash
export ANDROID_HOME=~/Android
export JAVA_HOME=/usr/lib/jvm/java-17-openjdk/

./gradlew assembleRelease
```

Outputs will be in `build/outputs/apk/release/WiVRn-release.apk`

#### Install apk with adb
Before using adb you must enable usb debugging on your device:
 * Pico - https://developer.picoxr.com/document/unity-openxr/set-up-the-development-environment/ (see first step)
 * Quest - https://developer.oculus.com/documentation/unity/unity-env-device-setup/#headset-setup (see "Set Up Meta Headset" and "Test an App on Headset" until step 4)

Also add your device in udev rules: https://wiki.archlinux.org/title/Android_Debug_Bridge#Adding_udev_rules

Then connect the device via usb to your computer and execute the following commands
```
# Start adb server
adb start-server

# Check if the device is connected
adb devices

# Install apk
adb install build/outputs/apk/release/WiVRn-release.apk

# When you're done, you can stop the adb server
adb kill-server
```
