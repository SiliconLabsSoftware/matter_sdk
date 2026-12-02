# Matter camera demo controller

A PC application (PyQt5) that demonstrates the complete Silicon Labs camera
solution as a Matter controller would use it:

```
PC: camera_controller_ui.py <--websocket--> chip-camera-controller
                                                  |  Matter (Wi-Fi or Thread)
                                                  v
                    SoC camera app (examples/camera-app/silabs)
                                                  |  MMIC (UART)
                                                  v
                    Linux camera host (examples/camera-app/silabs/host)
                                                  |  WebRTC media (IP network)
                                                  v
                    PC: chip-camera-controller --RTP--> camera_controller_ui.py
```

The UI:

-   commissions the SoC over **BLE-Thread**, **BLE-WiFi** or **on-network**,
    with the default passcode (20202021) and discriminator (3840) or values
    entered by hand,
-   reads the device (vendor, product, CameraAvStreamManagement FeatureMap,
    microphone and snapshot capabilities) and only enables what the camera
    supports,
-   starts and stops the live view, with audio when the camera has the Audio
    feature and a microphone, and displays it,
-   mutes the microphone (`MicrophoneMuted` attribute),
-   takes snapshots (over TCP when the device supports it, else MRP),
-   runs a demo sequence (**Run Demo**) that shows a ✅ or ❌ for each step.

All Matter operations go through `chip-camera-controller`
(`examples/camera-controller`), a chip-tool based controller of the SDK that
also implements the WebRTC requestor needed for the live view (chip-tool does
not). The UI starts it in interactive server mode and sends it chip-tool style
commands over a websocket.

## Contents

| File                      | Role                                                              |
| ------------------------- | ----------------------------------------------------------------- |
| `camera_controller_ui.py` | PyQt5 user interface                                              |
| `matter_controller.py`    | Runs `chip-camera-controller`, builds the commands, parses results |
| `rtp_media.py`            | Receives and decodes the live view RTP (H.264 video, Opus audio)  |
| `requirements.txt`        | Python dependencies                                               |

## Requirements

-   Linux (x86_64) or macOS (Apple silicon).
-   Python 3.9 or later.
-   `chip-camera-controller` built from this SDK (see below).
-   BLE commissioning: a Bluetooth LE adapter (BlueZ on Linux).
-   Thread devices: a Thread border router on the network of the PC, and its
    active operational dataset (`ot-ctl dataset active -x` on the border
    router).
-   Audio playback: the PortAudio library (`sudo apt install libportaudio2` on
    Ubuntu, `brew install portaudio` on macOS). Without it the UI runs without
    sound.

### chip-camera-controller

The UI relies on these changes of `examples/camera-controller`, included in
this SDK:

| Change                                              | Needed for                                                                        |
| --------------------------------------------------- | --------------------------------------------------------------------------------- |
| `--allow-large-payload` on cluster commands         | Snapshots larger than one MRP message (TCP session)                               |
| Command responses also logged as text (hex octet strings) | Snapshot images: the JSON output drops octet strings of 1280 bytes or more  |
| WebRTC commands fall back to MRP without TCP        | Live view with the Thread camera app, which has no TCP                            |
| `--audio-stream-id` option of `liveview start`      | Audio in the live view                                                            |
| `--enable-tcp-server` (and `--listen-port`)         | Cameras that open their own TCP session to the controller (see below)             |

Build it from the root of the Matter SDK (`third_party/matter_sdk`):

```sh
source scripts/activate.sh
./scripts/build/build_examples.py --target linux-x64-camera-controller build
# Binary: out/linux-x64-camera-controller/chip-camera-controller
```

On macOS (Apple silicon):

```sh
brew install cmake pkg-config openssl@3
git submodule update --init --recursive --depth 1 third_party/libdatachannel/repo
./scripts/run_in_build_env.sh "./scripts/build/build_examples.py --target darwin-arm64-camera-controller build"
# Binary: out/darwin-arm64-camera-controller/chip-camera-controller
```

-   Homebrew (`/opt/homebrew/bin`) must be in the `PATH`: libdatachannel is
    built with CMake and linked with Homebrew's OpenSSL, found with
    `pkg-config`.
-   The libdatachannel submodule is not checked out when the SDK submodules
    were initialized for the Silicon Labs platforms only.
-   The Command Line Tools compiler must match the macOS SDK it uses. A macOS
    SDK newer than the compiler (for example a `MacOSX27.0.sdk` left by a beta
    of the Command Line Tools) fails with
    `unknown attribute 'stack_protector_ignore'`. Remove that SDK, reinstall
    the Command Line Tools, or select the matching SDK, for example
    `export SDKROOT=$(xcrun --sdk macosx26.5 --show-sdk-path)`.
- Should `jni.h` be missing run `export JAVA_HOME=$(/usr/libexec/java_home)`

See `examples/camera-controller/README.md` for its build prerequisites.

## Installation

```sh
cd examples/camera-app/silabs/controller
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt
```

`av` (PyAV) brings its own FFmpeg libraries with the wheels.

## Running

```sh
python3 camera_controller_ui.py <path to chip-camera-controller> [options]
```

| Option                   | Default                | Description                                              |
| ------------------------ | ---------------------- | -------------------------------------------------------- |
| `--storage-directory`    | `~/.matter-camera-demo` | Fabric and commissioned nodes, controller log           |
| `--node-id`              | 1                      | Node ID given to the camera                              |
| `--endpoint`             | 1                      | Camera endpoint of the SoC                               |
| `--ws-port`              | 9002                   | Websocket port of the interactive server                 |
| `--ble-adapter`          | (system default)       | Bluetooth adapter index on Linux, 0 for `hci0`           |
| `--paa-trust-store-path` | (test PAAs)            | PAA certificates to verify the device attestation        |
| `--tcp-server`           | off                    | Start the controller as a TCP server (**TCP server** box) |

For example:

```sh
python3 camera_controller_ui.py ~/matter_sdk/out/linux-x64-camera-controller/chip-camera-controller --ble-adapter 0
```

The controller output goes to `camera-controller.log` in the storage
directory. Keep the storage directory to control already commissioned cameras
after a restart of the UI (**Read Device**).

The UI receives the live view on UDP ports 5000 (video) and 5001 (audio) of
127.0.0.1, where `chip-camera-controller` forwards the RTP packets: nothing
else may use them. It also starts `chip-camera-controller` with a do-nothing
`gst-launch-1.0` first in its `PATH` (in `<storage directory>/bin`), so that the
controller does not open its own video window.

## Demonstration procedure

1.  Start the camera host on the Raspberry Pi (see
    [../host/README.md](../host/README.md)) and flash the SoC camera app, then
    reset the SoC so that it advertises for commissioning.
2.  Start the UI. The status next to the controller name reads **Running**.
3.  Commission the SoC:
    -   **BLE-Thread**: paste the Thread dataset (hex).
    -   **BLE-WiFi**: enter the SSID and password of the network of the PC.
    -   **On-network**: the SoC must already be on the network of the PC (for
        example after an earlier commissioning).

    Change the passcode and discriminator when the device does not use the
    defaults. Check **Bypass device attestation** for devices whose
    attestation certificates are not trusted by the controller (development
    certificates). Commissioning takes up to a few minutes. The UI then reads
    the device and fills the **Device** panel.
4.  **Start Stream** allocates an audio stream (when **Audio** is checked and
    the camera has a microphone), runs `liveview start` (video stream
    allocation and WebRTC session) and displays the video. The status line
    shows when the first frames are received. **Stop Stream** ends the session
    and releases the streams.
5.  **Take Snapshot** allocates a snapshot stream if none is allocated, then
    sends CaptureSnapshot and displays the image, its size and the transport
    used. **Auto** tries a TCP session first, as the Wi-Fi camera app supports
    large messages, then MRP, which limits the image to about 1 KB (Thread).
6.  **Run Demo** chains the steps: read the device, start the live view (with
    audio if checked), wait for the media, take a snapshot, stop the live view.
    It prints, for example, `5 of 5 steps succeeded`.
7.  **Unpair** removes the camera from the fabric of the controller. Factory
    reset the SoC before commissioning it again.

The commands sent to the controller are shown in the log panel (`> ...`),
followed by their error status when they fail.

## Commands sent to chip-camera-controller

| Operation              | Command                                                                                                         |
| ---------------------- | --------------------------------------------------------------------------------------------------------------- |
| BLE-Thread             | `pairing ble-thread <node> hex:<dataset> <passcode> <discriminator>`                                            |
| BLE-WiFi               | `pairing ble-wifi <node> '<ssid>' '<password>' <passcode> <discriminator>`                                      |
| On-network             | `pairing onnetwork-long <node> <passcode> <discriminator>`                                                      |
| Device information     | `basicinformation read vendor-name / product-name`, `cameraavstreammanagement read feature-map / microphone-capabilities / snapshot-capabilities` |
| Audio stream           | `cameraavstreammanagement audio-stream-allocate 3 0 1 <rate> 32000 <depth> <node> <endpoint>`                   |
| Live view              | `liveview start <node> --min-res-width <w> --min-res-height <h> --min-framerate 30 [--audio-stream-id <id>]`, then `read allocated-video-streams` to find the video stream |
| Stop                   | `liveview stop <node> <video stream>`, `audio-stream-deallocate <id>`                                           |
| Snapshot stream        | `cameraavstreammanagement snapshot-stream-allocate 0 <fps> '{"width":..}' '{"width":..}' 90 <node> <endpoint>`  |
| Snapshot               | `cameraavstreammanagement capture-snapshot null '{"width":640,"height":480}' <node> <endpoint> --allow-large-payload 1` |
| Microphone mute        | `cameraavstreammanagement write microphone-muted <0/1> <node> <endpoint>`                                       |

## Limitations

-   **Thread**: without TCP, every Matter message must fit one IPv6 packet. The
    WebRTC SDP offer and answer may not fit (see the limitations of
    [../host/README.md](../host/README.md#limitations)), and snapshots are
    limited to about 1 KB.
-   **Snapshot transfer**: the image goes from the camera host to the SoC over
    the MMIC UART (about 11 kB/s), a 40 kB image takes a few seconds.
-   **Video**: one live view at a time, H.264 only (decoded on the PC by PyAV).
-   The controller WebRTC session is only stopped by `liveview stop`: after a
    UI crash, restart the controller (**Restart controller**) and the camera
    host.

## Troubleshooting

-   **Controller not started**: check the path given to the UI, then
    `camera-controller.log` in the storage directory. Another instance may
    already use the websocket port (`--ws-port`).
-   **"controller exited while running ..."**: `chip-camera-controller`
    crashed, its reason is at the end of `camera-controller.log`. Fix it, then
    click **Restart controller**. A macOS build that aborts in live view with
    `Unable to set certificate properties` was linked with BoringSSL, the
    macOS default: camera-controller must use the OpenSSL backend
    (`chip_crypto = "openssl"`, set in `examples/camera-controller/args.gni`),
    rebuild it.
-   **Commissioning fails on BLE**: check the adapter (`--ble-adapter`,
    `bluetoothctl show`) and that the SoC advertises (reset it). Commissioning
    again a device that is already on another fabric of the controller fails:
    factory reset it, or **Unpair** first.
-   **Commissioning fails on device attestation**: check **Bypass device
    attestation** or give `--paa-trust-store-path`.
-   **Live view: camera logs `LargePayload session requested but peer does not
    support TCP server`**: the camera sends its WebRTC answer and candidates on
    a TCP session. It reuses the TCP session the controller opened when there
    is one, otherwise it opens its own, which needs a controller TCP server.
    Check **TCP server** (or start with `--tcp-server`): the controller
    restarts, listens on UDP and TCP port 5542 and advertises TCP server
    support. Matter controllers of the SDK are TCP clients only by default.
-   **Live view: TCP connections closed right after `CASE_Sigma1`** (camera or
    controller logs `Closing connection with peer TCP:[fe80::...]`, the macOS
    controller logs `SO_LINGER: 22`): the PC drops TCP over link-local IPv6,
    UDP still works. Seen on a Mac with VPN or endpoint security network
    extensions (`systemextensionsctl list`, for example GlobalProtect or
    CrowdStrike Falcon). Matter prefers link-local addresses: the controller
    then moves on to the next resolved address of the camera (global IPv6 or
    IPv4) and the camera sends its answer on that TCP session. Check that the
    camera has a global IPv6 or IPv4 address on the network of the PC.
-   **Live view: no video frame**: the log panel shows the RTP packet count.
    No packet means the WebRTC session did not connect: check that the PC can
    reach the streaming interface of the camera host and the camera host log.
    Packets without frames mean the decoder waits for a key frame.
-   **No sound**: install PortAudio and `sounddevice`, and check the log for
    `audio: playback disabled`.
