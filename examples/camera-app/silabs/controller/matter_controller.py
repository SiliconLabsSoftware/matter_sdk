#
#    Copyright (c) 2026 Project CHIP Authors
#    All rights reserved.
#
#    Licensed under the Apache License, Version 2.0 (the "License");
#    you may not use this file except in compliance with the License.
#    You may obtain a copy of the License at
#
#        http://www.apache.org/licenses/LICENSE-2.0
#
#    Unless required by applicable law or agreed to in writing, software
#    distributed under the License is distributed on an "AS IS" BASIS,
#    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#    See the License for the specific language governing permissions and
#    limitations under the License.
#

"""Matter controller of the demo: runs chip-camera-controller in interactive server mode and sends it
chip-tool style commands over its websocket.

Each command returns {"results": [...], "logs": [...]}. Results are the attribute values and command
responses as JSON (structure fields keyed by their tag number), or {"error": ...}. Log messages are
base64-encoded.
"""

import asyncio
import base64
import json
import os
import re
import stat
from dataclasses import dataclass, field
from typing import Callable, List, Optional, Tuple

import websockets

DEFAULT_WS_PORT = 9002
CAMERA_ENDPOINT = 1

AVSM = "cameraavstreammanagement"

# CameraAvStreamManagement feature bits.
FEATURE_AUDIO = 0x01
FEATURE_VIDEO = 0x02
FEATURE_SNAPSHOT = 0x04
FEATURE_PRIVACY = 0x08
FEATURE_SPEAKER = 0x10
FEATURE_IMAGE_CONTROL = 0x20
FEATURE_WATERMARK = 0x40
FEATURE_ON_SCREEN_DISPLAY = 0x80
FEATURE_NAMES = [(FEATURE_VIDEO, "Video"), (FEATURE_AUDIO, "Audio"), (FEATURE_SNAPSHOT, "Snapshot"),
                 (FEATURE_PRIVACY, "Privacy"), (FEATURE_SPEAKER, "Speaker"), (FEATURE_IMAGE_CONTROL, "Image control")]

STREAM_USAGE_LIVE_VIEW = 3
# Without --min-bitrate, chip-camera-controller requests 10 kbps, which the camera honors with a gray, blurred image.
LIVE_VIEW_BIT_RATE = 2_000_000
AUDIO_CODEC_OPUS = 0
IMAGE_CODEC_JPEG = 0

# Command timeouts, in seconds (passed to the controller with --timeout).
COMMAND_TIMEOUT = 20
PAIRING_TIMEOUT = 180
SNAPSHOT_TIMEOUT = 40
# The camera writes the first image of a new snapshot stream once its camera pipeline is running.
SNAPSHOT_STREAM_START_DELAY = 2.0

# Replaces the GStreamer player chip-camera-controller starts for the live view: the UI receives
# the RTP packets itself. Exits with the controller (its parent).
_PLAYER_STUB = """#!/bin/sh
# Installed by camera_controller_ui.py: the UI displays the live view itself.
while kill -0 "$PPID" 2>/dev/null; do sleep 1; done
"""

# Logged by WebRTCManager::ProvideOffer once the camera answered VideoStreamAllocate.
_LIVE_VIEW_STREAM_LINE = re.compile(rb"Tracking stream ID (\d+) for WebRTC session")

_SNAPSHOT_DATA_LINE = re.compile(r"^\s*data: ([0-9A-F]*)\s*$")
_SNAPSHOT_CONTINUATION_LINE = re.compile(r"^\s*\.{4}: ([0-9A-F]+)\s*$")
_SNAPSHOT_END_LINE = re.compile(r"^\s*imageCodec: ")


class ControllerError(Exception):
    pass


def quote(argument: str) -> str:
    """Quotes an argument for the interactive mode tokenizer (std::quoted with single quotes)."""
    return "'" + argument.replace("\\", "\\\\").replace("'", "\\'") + "'"


def resolution_argument(width: int, height: int) -> str:
    return quote(json.dumps({"width": width, "height": height}, separators=(",", ":")))


@dataclass
class CommandResult:
    command: str
    results: List[dict] = field(default_factory=list)
    logs: List[str] = field(default_factory=list)
    timed_out: bool = False

    @property
    def error(self) -> str:
        """Interaction Model status name, FAILURE, TIMEOUT, or empty on success."""
        if self.timed_out:
            return "TIMEOUT"
        for result in self.results:
            if "error" in result:
                return str(result["error"])
        return ""

    @property
    def ok(self) -> bool:
        return not self.error

    def value(self, default=None):
        """Value of the first attribute report or command response."""
        for result in self.results:
            if "value" in result:
                return result["value"]
        return default


@dataclass
class DeviceInfo:
    vendor: str = ""
    product: str = ""
    features: int = 0
    microphone: Optional[dict] = None  # AudioCapabilitiesStruct
    snapshot_capabilities: List[dict] = field(default_factory=list)

    def has(self, feature: int) -> bool:
        return bool(self.features & feature)

    @property
    def has_microphone(self) -> bool:
        return self.has(FEATURE_AUDIO) and bool(self.microphone and self.microphone.get("1"))

    def feature_text(self) -> str:
        return ", ".join(name for bit, name in FEATURE_NAMES if self.has(bit)) or "none"


@dataclass
class Snapshot:
    image: bytes
    codec: int
    width: int
    height: int
    transport: str


class CameraController:
    def __init__(self, binary: str, storage_directory: str, log: Callable[[str], None], ws_port: int = DEFAULT_WS_PORT,
                 extra_arguments: Optional[List[str]] = None):
        self._binary = binary
        self._storage_directory = os.path.abspath(os.path.expanduser(storage_directory))
        self._log = log
        self._ws_port = ws_port
        self._extra_arguments = extra_arguments or []
        self._process: Optional[asyncio.subprocess.Process] = None
        self._log_file = None
        self._socket = None
        self._lock = asyncio.Lock()
        # Accept TCP connections from the camera (large payload sessions), applied when the controller starts.
        self.tcp_server = False

    @property
    def running(self) -> bool:
        return self._process is not None and self._process.returncode is None and self._socket is not None

    @property
    def log_path(self) -> str:
        return os.path.join(self._storage_directory, "camera-controller.log")

    # Process

    async def start(self, timeout: float = 20.0):
        if not os.access(self._binary, os.X_OK):
            raise ControllerError(f"{self._binary} is not an executable")
        os.makedirs(self._storage_directory, exist_ok=True)

        stub_directory = os.path.join(self._storage_directory, "bin")
        os.makedirs(stub_directory, exist_ok=True)
        stub = os.path.join(stub_directory, "gst-launch-1.0")
        with open(stub, "w", encoding="utf-8") as script:
            script.write(_PLAYER_STUB)
        os.chmod(stub, os.stat(stub).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
        environment = dict(os.environ, PATH=stub_directory + os.pathsep + os.environ.get("PATH", ""))

        arguments = [self._binary, "interactive", "server", "--port", str(self._ws_port),
                     "--storage-directory", self._storage_directory] + self._extra_arguments
        if self.tcp_server:
            arguments += ["--enable-tcp-server", "1"]
        self._log_file = open(self.log_path, "ab")
        self._process = await asyncio.create_subprocess_exec(*arguments, stdin=asyncio.subprocess.DEVNULL,
                                                             stdout=self._log_file, stderr=asyncio.subprocess.STDOUT,
                                                             env=environment)
        self._log(f"Started {os.path.basename(self._binary)} (pid {self._process.pid}), "
                  f"TCP {'server and client' if self.tcp_server else 'client only'}, log: {self.log_path}")

        deadline = asyncio.get_running_loop().time() + timeout
        while True:
            if self._process.returncode is not None:
                raise ControllerError(f"controller exited with code {self._process.returncode}, see {self.log_path}")
            try:
                self._socket = await websockets.connect(f"ws://127.0.0.1:{self._ws_port}", max_size=None,
                                                        ping_interval=None, open_timeout=2)
                return
            except (OSError, asyncio.TimeoutError, websockets.exceptions.WebSocketException):
                if asyncio.get_running_loop().time() > deadline:
                    raise ControllerError(f"no websocket on port {self._ws_port}, see {self.log_path}")
                await asyncio.sleep(0.5)

    async def stop(self):
        if self._socket is not None:
            try:
                await asyncio.wait_for(self._socket.send("quit()"), 2)
                await asyncio.wait_for(self._socket.close(), 2)
            except Exception:
                pass
            self._socket = None
        if self._process is not None and self._process.returncode is None:
            try:
                await asyncio.wait_for(self._process.wait(), 5)
            except asyncio.TimeoutError:
                self._process.terminate()
                try:
                    await asyncio.wait_for(self._process.wait(), 3)
                except asyncio.TimeoutError:
                    self._process.kill()
        self._process = None
        if self._log_file is not None:
            self._log_file.close()
            self._log_file = None

    def kill(self):
        """Synchronous cleanup when the event loop is gone."""
        if self._process is not None and self._process.returncode is None:
            self._process.kill()

    # Commands

    async def run(self, command: str, timeout: float = COMMAND_TIMEOUT) -> CommandResult:
        """Runs one command; timeout must cover the --timeout given to the controller."""
        if not self.running:
            raise ControllerError(f"controller not running, see {self.log_path}")
        self._log(f"> {command}")
        async with self._lock:
            try:
                await self._socket.send(command)
                raw = await asyncio.wait_for(self._socket.recv(), timeout + 10)
            except asyncio.TimeoutError:
                # The answer may still come: reconnecting is the only way to resynchronize.
                self._log("No answer from the controller, reconnecting")
                await self._reconnect()
                return CommandResult(command, timed_out=True)
            except websockets.exceptions.ConnectionClosed:
                # The controller exited (e.g. crashed) while running the command.
                self._socket = None
                raise ControllerError(f"controller exited while running '{command.split(' --')[0]}', "
                                      f"see the end of {self.log_path}, then restart it") from None
        reply = json.loads(raw)
        result = CommandResult(command, reply.get("results", []), [_decode_log(entry) for entry in reply.get("logs", [])])
        if not result.ok:
            self._log(f"< {result.error}")
        return result

    async def _reconnect(self):
        try:
            await self._socket.close()
        except Exception:
            pass
        self._socket = None
        try:
            self._socket = await websockets.connect(f"ws://127.0.0.1:{self._ws_port}", max_size=None,
                                                    ping_interval=None, open_timeout=5)
        except (OSError, asyncio.TimeoutError, websockets.exceptions.WebSocketException):
            raise ControllerError(f"controller not reachable anymore, see {self.log_path}") from None

    async def read(self, cluster: str, attribute: str, node: int, endpoint: int) -> CommandResult:
        return await self.run(f"{cluster} read {attribute} {node} {endpoint} --timeout {COMMAND_TIMEOUT}")

    async def invoke(self, cluster: str, command: str, arguments: str, node: int, endpoint: int,
                     timeout: int = COMMAND_TIMEOUT, options: str = "") -> CommandResult:
        line = f"{cluster} {command} {arguments} {node} {endpoint} --timeout {timeout}"
        return await self.run(f"{line} {options}" if options else line, timeout)

    # Commissioning

    async def commission_ble_thread(self, node: int, dataset_hex: str, passcode: int, discriminator: int,
                                    bypass_attestation: bool) -> CommandResult:
        dataset = dataset_hex.strip().lower()
        dataset = dataset[4:] if dataset.startswith("hex:") else dataset
        return await self._pair(f"ble-thread {node} hex:{dataset} {passcode} {discriminator}", bypass_attestation)

    async def commission_ble_wifi(self, node: int, ssid: str, password: str, passcode: int, discriminator: int,
                                  bypass_attestation: bool) -> CommandResult:
        return await self._pair(f"ble-wifi {node} {quote(ssid)} {quote(password)} {passcode} {discriminator}",
                                bypass_attestation)

    async def commission_on_network(self, node: int, passcode: int, discriminator: int,
                                    bypass_attestation: bool) -> CommandResult:
        return await self._pair(f"onnetwork-long {node} {passcode} {discriminator}", bypass_attestation)

    async def _pair(self, arguments: str, bypass_attestation: bool) -> CommandResult:
        options = f" --timeout {PAIRING_TIMEOUT}"
        if bypass_attestation:
            options += " --bypass-attestation-verifier 1"
        return await self.run(f"pairing {arguments}{options}", PAIRING_TIMEOUT)

    async def unpair(self, node: int) -> CommandResult:
        return await self.run(f"pairing unpair {node} --timeout {COMMAND_TIMEOUT}")

    # Camera

    async def read_device_info(self, node: int, endpoint: int) -> Tuple[Optional[DeviceInfo], str]:
        info = DeviceInfo()
        result = await self.read(AVSM, "feature-map", node, endpoint)
        if not result.ok or result.value() is None:
            return None, f"FeatureMap: {result.error or 'no value'}"
        info.features = int(result.value())

        for attribute, name in (("vendor-name", "vendor"), ("product-name", "product")):
            result = await self.read("basicinformation", attribute, node, 0)
            setattr(info, name, str(result.value("")) if result.ok else "")
        if info.has(FEATURE_AUDIO):
            result = await self.read(AVSM, "microphone-capabilities", node, endpoint)
            info.microphone = result.value() if result.ok else None
        if info.has(FEATURE_SNAPSHOT):
            result = await self.read(AVSM, "snapshot-capabilities", node, endpoint)
            info.snapshot_capabilities = list(result.value([]) or []) if result.ok else []
        return info, ""

    async def allocated_stream_ids(self, attribute: str, node: int, endpoint: int) -> Optional[List[int]]:
        """IDs of the allocated video, audio or snapshot streams (field 0 of each structure)."""
        result = await self.read(AVSM, attribute, node, endpoint)
        if not result.ok:
            return None
        return [int(stream["0"]) for stream in (result.value([]) or []) if isinstance(stream, dict) and "0" in stream]

    async def allocate_audio_stream(self, node: int, endpoint: int, microphone: dict) -> Tuple[Optional[int], str]:
        """Opus stream within the microphone capabilities."""
        rates = microphone.get("2") or [48000]
        depths = microphone.get("3") or [16]
        rate = 48000 if 48000 in rates else rates[0]
        depth = 16 if 16 in depths else depths[0]
        result = await self.invoke(AVSM, "audio-stream-allocate",
                                   f"{STREAM_USAGE_LIVE_VIEW} {AUDIO_CODEC_OPUS} 1 {rate} 32000 {depth}", node, endpoint)
        value = result.value()
        if not result.ok or not isinstance(value, dict):
            return None, f"AudioStreamAllocate: {result.error or 'no response'}"
        return int(value["0"]), ""

    async def deallocate_audio_stream(self, node: int, endpoint: int, stream_id: int) -> CommandResult:
        return await self.invoke(AVSM, "audio-stream-deallocate", str(stream_id), node, endpoint)

    async def release_unused_video_streams(self, node: int, endpoint: int):
        """Deallocates the video streams no WebRTC session uses (ReferenceCount 0), e.g. left by an earlier run.

        The camera host has a single encoder: a stale stream with other parameters blocks the new allocation.
        """
        result = await self.read(AVSM, "allocated-video-streams", node, endpoint)
        for stream in (result.value([]) or []) if result.ok else []:
            if isinstance(stream, dict) and "0" in stream and int(stream.get("12", 0)) == 0:
                await self.invoke(AVSM, "video-stream-deallocate", str(stream["0"]), node, endpoint)

    async def start_live_view(self, node: int, width: int, height: int, frame_rate: int,
                              audio_stream: Optional[int], info: DeviceInfo) -> CommandResult:
        """VideoStreamAllocate and WebRTC ProvideOffer by the controller. Returns before the session is up."""
        command = (f"liveview start {node} --min-res-width {width} --min-res-height {height} "
                   f"--min-framerate {frame_rate} --min-bitrate {LIVE_VIEW_BIT_RATE}")
        if audio_stream is not None:
            command += f" --audio-stream-id {audio_stream}"
        # The camera requires these optional fields exactly when it has the matching feature.
        if info.has(FEATURE_WATERMARK):
            command += " --watermark-enabled 0"
        if info.has(FEATURE_ON_SCREEN_DISPLAY):
            command += " --osd-enabled 0"
        return await self.run(command)

    def log_size(self) -> int:
        try:
            return os.path.getsize(self.log_path)
        except OSError:
            return 0

    def live_view_stream_id(self, log_offset: int) -> Optional[int]:
        """Video stream of the last live view started by the controller, logged after log_offset.

        The camera may reuse an already allocated stream, so it cannot be found by comparing
        AllocatedVideoStreams before and after the allocation.
        """
        try:
            with open(self.log_path, "rb") as log:
                log.seek(log_offset)
                matches = _LIVE_VIEW_STREAM_LINE.findall(log.read())
        except OSError:
            return None
        return int(matches[-1]) if matches else None

    async def stop_live_view(self, node: int, video_stream: int) -> CommandResult:
        return await self.run(f"liveview stop {node} {video_stream}")

    async def ensure_snapshot_stream(self, node: int, endpoint: int, info: DeviceInfo) -> Tuple[Optional[int], str]:
        streams = await self.allocated_stream_ids("allocated-snapshot-streams", node, endpoint)
        if streams:
            return streams[0], ""
        capability = info.snapshot_capabilities[0] if info.snapshot_capabilities else {}
        resolution = capability.get("0") or {"0": 640, "1": 480}
        width, height = int(resolution.get("0", 640)), int(resolution.get("1", 480))
        frame_rate = int(capability.get("1", 30))
        arguments = (f"{IMAGE_CODEC_JPEG} {frame_rate} {resolution_argument(width, height)} "
                     f"{resolution_argument(width, height)} 90")
        # The camera requires these optional fields exactly when it has the matching feature.
        options = []
        if info.has(FEATURE_WATERMARK):
            options.append("--WatermarkEnabled 0")
        if info.has(FEATURE_ON_SCREEN_DISPLAY):
            options.append("--OSDEnabled 0")
        result = await self.invoke(AVSM, "snapshot-stream-allocate", arguments, node, endpoint,
                                   options=" ".join(options))
        value = result.value()
        if not result.ok or not isinstance(value, dict):
            return None, f"SnapshotStreamAllocate: {result.error or 'no response'}"
        await asyncio.sleep(SNAPSHOT_STREAM_START_DELAY)
        return int(value["0"]), ""

    async def capture_snapshot(self, node: int, endpoint: int, width: int, height: int,
                               transport: str) -> Tuple[Optional[Snapshot], str]:
        """transport: "auto" (TCP, then MRP when the device has no TCP), "tcp" or "mrp"."""
        attempts = {"auto": [True, False], "tcp": [True], "mrp": [False]}[transport]
        error = ""
        for large_payload in attempts:
            result = await self.invoke(AVSM, "capture-snapshot", f"null {resolution_argument(width, height)}", node,
                                       endpoint, SNAPSHOT_TIMEOUT, f"--allow-large-payload {int(large_payload)}")
            name = "TCP" if large_payload else "MRP"
            if result.ok:
                snapshot = _parse_snapshot(result, name, width, height)
                if snapshot is not None:
                    return snapshot, ""
                return None, "no image in the CaptureSnapshotResponse"
            error = f"CaptureSnapshot over {name}: {result.error}"
            # A status from the camera does not depend on the transport.
            if result.error not in ("FAILURE", "TIMEOUT"):
                break
        return None, error

    async def set_microphone_muted(self, node: int, endpoint: int, muted: bool) -> CommandResult:
        return await self.run(f"{AVSM} write microphone-muted {int(muted)} {node} {endpoint} --timeout {COMMAND_TIMEOUT}")


def _decode_log(entry: dict) -> str:
    try:
        return base64.b64decode(entry.get("message", "")).decode("utf-8", errors="replace")
    except (ValueError, TypeError):
        return ""


def _parse_snapshot(result: CommandResult, transport: str, width: int, height: int) -> Optional[Snapshot]:
    """The image comes from the hex text log of the response: the JSON drops octet strings of 1280 bytes
    or more. Codec and resolution come from the JSON when present."""
    value = result.value() if isinstance(result.value(), dict) else {}
    codec = int(value.get("1", IMAGE_CODEC_JPEG))
    resolution = value.get("2") if isinstance(value.get("2"), dict) else {}
    width = int(resolution.get("0", width))
    height = int(resolution.get("1", height))

    chunks: Optional[List[str]] = None
    for line in result.logs:
        if chunks is None:
            match = _SNAPSHOT_DATA_LINE.match(line)
            if match:
                chunks = [match.group(1)]
            continue
        match = _SNAPSHOT_CONTINUATION_LINE.match(line)
        if match:
            chunks.append(match.group(1))
        elif _SNAPSHOT_END_LINE.match(line):
            break
    if chunks:
        try:
            return Snapshot(bytes.fromhex("".join(chunks)), codec, width, height, transport)
        except ValueError:
            pass

    data = value.get("0")
    if isinstance(data, str) and data.startswith("base64:"):
        return Snapshot(base64.b64decode(data[len("base64:"):]), codec, width, height, transport)
    return None
