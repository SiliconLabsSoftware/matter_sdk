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

"""Receives the media of the live view: chip-camera-controller forwards the RTP packets of the WebRTC
session to 127.0.0.1:5000 (H.264 video) and 127.0.0.1:5001 (Opus audio). Video is decoded with PyAV,
audio is decoded with PyAV and played with sounddevice (optional)."""

import socket
import struct
import threading
import time
from typing import Callable, List, Optional

import av

# Destinations hardcoded in examples/camera-controller/webrtc-manager/WebRTCManager.cpp.
VIDEO_RTP_PORT = 5000
AUDIO_RTP_PORT = 5001

AUDIO_SAMPLE_RATE = 48000
AUDIO_CHANNELS = 2
# Audio queued for playback beyond this is dropped, to keep the latency low.
MAX_AUDIO_LATENCY_S = 0.5

_START_CODE = b"\x00\x00\x00\x01"


def parse_rtp(packet: bytes):
    """Returns (marker, sequence number, timestamp, payload), or None for a packet that is not RTP."""
    if len(packet) < 12 or packet[0] >> 6 != 2:
        return None
    csrc_count = packet[0] & 0x0F
    offset = 12 + 4 * csrc_count
    if packet[0] & 0x10:  # Header extension
        if len(packet) < offset + 4:
            return None
        offset += 4 + 4 * struct.unpack_from("!H", packet, offset + 2)[0]
    end = len(packet)
    if packet[0] & 0x20:  # Padding
        end -= packet[-1]
    if offset >= end:
        return None
    marker = bool(packet[1] & 0x80)
    sequence, timestamp = struct.unpack_from("!HI", packet, 2)
    return marker, sequence, timestamp, packet[offset:end]


class H264Depacketizer:
    """RFC 6184 depacketization (single NAL units, STAP-A, FU-A) into Annex-B access units."""

    def __init__(self):
        self._nals: List[bytes] = []
        self._timestamp: Optional[int] = None
        self._fragment: Optional[bytearray] = None
        self._last_sequence: Optional[int] = None

    def feed(self, packet: bytes) -> List[bytes]:
        """Returns the access units completed by this packet."""
        parsed = parse_rtp(packet)
        if parsed is None:
            return []
        marker, sequence, timestamp, payload = parsed
        completed = []

        if self._timestamp is not None and timestamp != self._timestamp:
            completed += self._flush()
        self._timestamp = timestamp

        lost = self._last_sequence is not None and sequence != (self._last_sequence + 1) & 0xFFFF
        self._last_sequence = sequence
        if lost:
            self._fragment = None

        nal_type = payload[0] & 0x1F
        if 1 <= nal_type <= 23:
            self._nals.append(payload)
        elif nal_type == 24:  # STAP-A
            offset = 1
            while offset + 2 <= len(payload):
                size = struct.unpack_from("!H", payload, offset)[0]
                offset += 2
                if size == 0 or offset + size > len(payload):
                    break
                self._nals.append(payload[offset:offset + size])
                offset += size
        elif nal_type == 28 and len(payload) > 2:  # FU-A
            header = payload[1]
            if header & 0x80:
                self._fragment = bytearray([(payload[0] & 0xE0) | (header & 0x1F)]) + payload[2:]
            elif self._fragment is not None:
                self._fragment += payload[2:]
            if header & 0x40 and self._fragment is not None:
                self._nals.append(bytes(self._fragment))
                self._fragment = None

        if marker:
            completed += self._flush()
        return completed

    def _flush(self) -> List[bytes]:
        nals, self._nals = self._nals, []
        self._fragment = None
        return [b"".join(_START_CODE + nal for nal in nals)] if nals else []


class _UdpReceiver(threading.Thread):
    def __init__(self, port: int, name: str, log: Callable[[str], None]):
        super().__init__(name=name, daemon=True)
        self._log = log
        self._stop_event = threading.Event()
        self.packets = 0
        self._socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._socket.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._socket.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2 * 1024 * 1024)
        self._socket.bind(("127.0.0.1", port))
        self._socket.settimeout(0.5)

    def stop(self):
        self._stop_event.set()

    def run(self):
        while not self._stop_event.is_set():
            try:
                packet = self._socket.recv(65536)
            except socket.timeout:
                continue
            except OSError as error:
                self._log(f"{self.name}: {error}")
                break
            self.packets += 1
            try:
                self.on_packet(packet)
            except Exception as error:  # Keep receiving whatever a packet contains.
                self._log(f"{self.name}: {error}")
        self._socket.close()

    def on_packet(self, packet: bytes):
        raise NotImplementedError


class VideoReceiver(_UdpReceiver):
    """Decodes the H.264 RTP stream. latest_frame() returns the last decoded frame (RGB numpy array)."""

    def __init__(self, log: Callable[[str], None]):
        super().__init__(VIDEO_RTP_PORT, "video", log)
        self._depacketizer = H264Depacketizer()
        self._decoder = av.CodecContext.create("h264", "r")
        self._lock = threading.Lock()
        self._frame = None
        self._new_frame = False
        self.frames = 0
        self._last_error = 0.0

    def latest_frame(self):
        """Last decoded frame if it was not returned yet, else None."""
        with self._lock:
            if not self._new_frame:
                return None
            self._new_frame = False
            return self._frame

    def reset(self):
        with self._lock:
            self._frame = None
            self._new_frame = False
            self.frames = 0

    def on_packet(self, packet: bytes):
        for access_unit in self._depacketizer.feed(packet):
            try:
                frames = self._decoder.decode(av.Packet(access_unit))
            except Exception as error:
                # Expected until the first key frame, and after a packet loss.
                now = time.monotonic()
                if now - self._last_error > 5:
                    self._last_error = now
                    self._log(f"video: decoding error ({error}), waiting for a key frame")
                continue
            for frame in frames:
                rgb = frame.to_ndarray(format="rgb24")
                with self._lock:
                    self._frame = rgb
                    self._new_frame = True
                    self.frames += 1


class AudioReceiver(_UdpReceiver):
    """Decodes the Opus RTP stream and plays it on the default output device."""

    def __init__(self, log: Callable[[str], None]):
        super().__init__(AUDIO_RTP_PORT, "audio", log)
        self.frames = 0
        self.playing = False
        self.muted = False
        self._buffer = bytearray()
        self._buffer_lock = threading.Lock()
        self._decoder = av.CodecContext.create("opus", "r")
        self._decoder.sample_rate = AUDIO_SAMPLE_RATE
        try:
            self._decoder.layout = "stereo"
        except (AttributeError, ValueError):
            self._decoder.channels = AUDIO_CHANNELS  # Older PyAV
        self._resampler = av.AudioResampler(format="s16", layout="stereo", rate=AUDIO_SAMPLE_RATE)
        self._stream = None
        try:
            import sounddevice
            self._stream = sounddevice.RawOutputStream(samplerate=AUDIO_SAMPLE_RATE, channels=AUDIO_CHANNELS,
                                                       dtype="int16", callback=self._play)
            self._stream.start()
            self.playing = True
        except Exception as error:  # Missing module, PortAudio library or output device.
            log(f"audio: playback disabled ({error})")

    def stop(self):
        super().stop()
        if self._stream is not None:
            self._stream.stop()
            self._stream.close()
            self._stream = None

    def reset(self):
        with self._buffer_lock:
            self._buffer.clear()
        self.frames = 0

    def on_packet(self, packet: bytes):
        parsed = parse_rtp(packet)
        if parsed is None:
            return
        for frame in self._decoder.decode(av.Packet(parsed[3])):
            self.frames += 1
            resampled = self._resampler.resample(frame)
            for pcm in (resampled if isinstance(resampled, list) else [resampled]):
                if pcm is None or self.muted or self._stream is None:
                    continue
                data = pcm.to_ndarray().tobytes()
                with self._buffer_lock:
                    self._buffer += data
                    excess = len(self._buffer) - int(MAX_AUDIO_LATENCY_S * AUDIO_SAMPLE_RATE) * AUDIO_CHANNELS * 2
                    if excess > 0:
                        del self._buffer[:excess]

    def _play(self, output, frame_count, time_info, status):
        size = frame_count * AUDIO_CHANNELS * 2
        with self._buffer_lock:
            chunk = bytes(self._buffer[:size])
            del self._buffer[:size]
        output[:len(chunk)] = chunk
        if len(chunk) < size:
            output[len(chunk):] = b"\x00" * (size - len(chunk))
