#!/usr/bin/env python3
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

"""Matter camera demo controller: commissions the Silabs camera SoC and drives the complete solution
(SoC + Linux camera host) through chip-camera-controller: live view with audio, snapshots, controls.
"""

import argparse
import asyncio
import os
import sys
import time
from dataclasses import dataclass
from typing import Awaitable, Callable, List, Optional, Tuple

import qasync
from PyQt5.QtCore import Qt, QTimer
from PyQt5.QtGui import QColor, QFont, QImage, QPixmap
from PyQt5.QtWidgets import (QApplication, QCheckBox, QComboBox, QFormLayout, QGroupBox, QHBoxLayout, QLabel, QLineEdit,
                             QListWidget, QListWidgetItem, QMainWindow, QPlainTextEdit, QPushButton, QSpinBox, QSplitter,
                             QVBoxLayout, QWidget)

import matter_controller as mc
from rtp_media import AudioReceiver, VideoReceiver

PASSED = "\u2705"
FAILED = "\u274C"

DEFAULT_PASSCODE = 20202021
DEFAULT_DISCRIMINATOR = 3840

METHOD_BLE_THREAD = "BLE-Thread"
METHOD_BLE_WIFI = "BLE-WiFi"
METHOD_ON_NETWORK = "On-network"

RESOLUTIONS = [(640, 480), (640, 360), (1280, 720)]
LIVE_VIEW_FRAME_RATE = 30
# WebRTC negotiation through the SoC, camera start on the host.
FIRST_FRAME_TIMEOUT = 30.0
STREAM_ID_TIMEOUT = 10.0


@dataclass
class StepResult:
    name: str
    passed: bool
    detail: str


@dataclass
class LiveView:
    video_stream: Optional[int] = None
    audio_stream: Optional[int] = None


class MainWindow(QMainWindow):
    def __init__(self, arguments: argparse.Namespace):
        super().__init__()
        self.setWindowTitle("Matter camera demo controller")
        self.resize(1400, 900)

        extra = []
        if arguments.ble_adapter is not None:
            extra += ["--ble-adapter", str(arguments.ble_adapter)]
        if arguments.paa_trust_store_path:
            extra += ["--paa-trust-store-path", arguments.paa_trust_store_path]
        self._controller = mc.CameraController(arguments.controller, arguments.storage_directory, self._log,
                                               arguments.ws_port, extra)
        self._controller.tcp_server = arguments.tcp_server
        self._info: Optional[mc.DeviceInfo] = None
        self._live: Optional[LiveView] = None
        self._busy = False
        self._video: Optional[VideoReceiver] = None
        self._audio: Optional[AudioReceiver] = None

        # Top bar: controller and target node
        self._controller_status = QLabel("Stopped")
        self._restart_button = QPushButton("Restart controller")
        self._restart_button.clicked.connect(self._on_restart_controller)
        self._tcp_server = QCheckBox("TCP server")
        self._tcp_server.setToolTip("Let the camera open TCP (large payload) sessions to the controller, e.g. for the "
                                    "WebRTC answer. Restarts the controller.")
        self._tcp_server.setChecked(arguments.tcp_server)
        self._tcp_server.toggled.connect(self._on_tcp_server_toggled)
        self._node = QSpinBox()
        self._node.setRange(1, 0x7FFFFFFF)
        self._node.setValue(arguments.node_id)
        self._endpoint = QSpinBox()
        self._endpoint.setRange(0, 0xFFFE)
        self._endpoint.setValue(arguments.endpoint)
        bar = QHBoxLayout()
        bar.addWidget(QLabel(f"Controller: {os.path.basename(arguments.controller)}"))
        bar.addWidget(self._controller_status)
        bar.addWidget(self._restart_button)
        bar.addWidget(self._tcp_server)
        bar.addSpacing(20)
        bar.addWidget(QLabel("Node ID:"))
        bar.addWidget(self._node)
        bar.addWidget(QLabel("Camera endpoint:"))
        bar.addWidget(self._endpoint)
        bar.addStretch()

        left = QVBoxLayout()
        left.addWidget(self._build_commissioning())
        left.addWidget(self._build_device_info())
        left.addWidget(self._build_demo(), 1)
        left_widget = QWidget()
        left_widget.setLayout(left)

        splitter = QSplitter(Qt.Horizontal)
        splitter.addWidget(left_widget)
        splitter.addWidget(self._build_media())
        splitter.setSizes([520, 880])

        self._log_view = QPlainTextEdit()
        self._log_view.setReadOnly(True)
        self._log_view.setMaximumBlockCount(3000)
        self._log_view.setFont(QFont("monospace"))

        vertical = QSplitter(Qt.Vertical)
        vertical.addWidget(splitter)
        vertical.addWidget(self._log_view)
        vertical.setSizes([700, 200])

        layout = QVBoxLayout()
        layout.addLayout(bar)
        layout.addWidget(vertical, 1)
        central = QWidget()
        central.setLayout(layout)
        self.setCentralWidget(central)

        self._on_method_changed()
        self._update_buttons()

        # Pulls the decoded video frames, and notices a controller that exited.
        self._frame_timer = QTimer(self)
        self._frame_timer.timeout.connect(self._refresh)
        self._frame_timer.start(33)

    # Layout

    def _build_commissioning(self) -> QGroupBox:
        self._method = QComboBox()
        self._method.addItems([METHOD_BLE_THREAD, METHOD_BLE_WIFI, METHOD_ON_NETWORK])
        self._method.currentIndexChanged.connect(self._on_method_changed)
        self._passcode = QSpinBox()
        self._passcode.setRange(1, 99999998)
        self._passcode.setValue(DEFAULT_PASSCODE)
        self._discriminator = QSpinBox()
        self._discriminator.setRange(0, 4095)
        self._discriminator.setValue(DEFAULT_DISCRIMINATOR)
        self._dataset = QLineEdit()
        self._dataset.setPlaceholderText("Active operational dataset (hex), e.g. from 'ot-ctl dataset active -x'")
        self._ssid = QLineEdit()
        self._password = QLineEdit()
        self._password.setEchoMode(QLineEdit.Password)
        self._bypass_attestation = QCheckBox("Bypass device attestation (development devices)")

        self._commission_button = QPushButton("Commission")
        self._commission_button.clicked.connect(self._on_commission)
        self._read_button = QPushButton("Read Device")
        self._read_button.clicked.connect(self._on_read_device)
        self._unpair_button = QPushButton("Unpair")
        self._unpair_button.clicked.connect(self._on_unpair)
        buttons = QHBoxLayout()
        buttons.addWidget(self._commission_button)
        buttons.addWidget(self._read_button)
        buttons.addWidget(self._unpair_button)
        self._commission_status = QLabel("")
        self._commission_status.setWordWrap(True)

        form = QFormLayout()
        form.addRow("Method:", self._method)
        form.addRow("Passcode:", self._passcode)
        form.addRow("Discriminator:", self._discriminator)
        self._dataset_label = QLabel("Thread dataset:")
        form.addRow(self._dataset_label, self._dataset)
        self._ssid_label = QLabel("Wi-Fi SSID:")
        form.addRow(self._ssid_label, self._ssid)
        self._password_label = QLabel("Wi-Fi password:")
        form.addRow(self._password_label, self._password)
        form.addRow(self._bypass_attestation)
        form.addRow(buttons)
        form.addRow(self._commission_status)
        group = QGroupBox("Commissioning")
        group.setLayout(form)
        return group

    def _build_device_info(self) -> QGroupBox:
        self._info_vendor = QLabel("-")
        self._info_product = QLabel("-")
        self._info_features = QLabel("-")
        self._info_features.setWordWrap(True)
        self._info_microphone = QLabel("-")
        self._info_snapshot = QLabel("-")
        form = QFormLayout()
        form.addRow("Vendor:", self._info_vendor)
        form.addRow("Product:", self._info_product)
        form.addRow("Features:", self._info_features)
        form.addRow("Microphone:", self._info_microphone)
        form.addRow("Snapshots:", self._info_snapshot)
        group = QGroupBox("Device")
        group.setLayout(form)
        return group

    def _build_demo(self) -> QGroupBox:
        self._demo_button = QPushButton("Run Demo")
        self._demo_button.clicked.connect(self._on_run_demo)
        self._results = QListWidget()
        self._results.setFont(QFont("monospace"))
        self._summary = QLabel("")
        self._summary.setFont(QFont("", 11, QFont.Bold))
        layout = QVBoxLayout()
        layout.addWidget(self._demo_button)
        layout.addWidget(self._results, 1)
        layout.addWidget(self._summary)
        group = QGroupBox("Demo sequence")
        group.setLayout(layout)
        return group

    def _build_media(self) -> QWidget:
        self._video_view = QLabel("No video")
        self._video_view.setAlignment(Qt.AlignCenter)
        self._video_view.setMinimumSize(640, 360)
        self._video_view.setStyleSheet("background-color: black; color: gray;")

        self._start_stream_button = QPushButton("Start Stream")
        self._start_stream_button.clicked.connect(self._on_start_stream)
        self._stop_stream_button = QPushButton("Stop Stream")
        self._stop_stream_button.clicked.connect(self._on_stop_stream)
        self._resolution = QComboBox()
        for width, height in RESOLUTIONS:
            self._resolution.addItem(f"{width}x{height}", (width, height))
        self._with_audio = QCheckBox("Audio")
        self._with_audio.setToolTip("Enabled when the camera has the Audio feature and a microphone")
        self._mute = QCheckBox("Mute microphone")
        self._mute.toggled.connect(self._on_mute)
        stream_buttons = QHBoxLayout()
        stream_buttons.addWidget(self._start_stream_button)
        stream_buttons.addWidget(self._stop_stream_button)
        stream_buttons.addWidget(QLabel("Min. resolution:"))
        stream_buttons.addWidget(self._resolution)
        stream_buttons.addWidget(self._with_audio)
        stream_buttons.addWidget(self._mute)
        stream_buttons.addStretch()
        self._stream_status = QLabel("")

        self._snapshot_button = QPushButton("Take Snapshot")
        self._snapshot_button.clicked.connect(self._on_snapshot)
        self._snapshot_transport = QComboBox()
        self._snapshot_transport.addItem("Auto (TCP, else MRP)", "auto")
        self._snapshot_transport.addItem("TCP (large payload)", "tcp")
        self._snapshot_transport.addItem("MRP (about 1 KB)", "mrp")
        snapshot_buttons = QHBoxLayout()
        snapshot_buttons.addWidget(self._snapshot_button)
        snapshot_buttons.addWidget(QLabel("Transport:"))
        snapshot_buttons.addWidget(self._snapshot_transport)
        snapshot_buttons.addStretch()
        self._snapshot_view = QLabel("No snapshot")
        self._snapshot_view.setAlignment(Qt.AlignCenter)
        self._snapshot_view.setMinimumSize(320, 180)
        self._snapshot_view.setStyleSheet("background-color: #202020; color: gray;")
        self._snapshot_info = QLabel("")

        layout = QVBoxLayout()
        layout.addWidget(QLabel("Live view"))
        layout.addWidget(self._video_view, 3)
        layout.addLayout(stream_buttons)
        layout.addWidget(self._stream_status)
        layout.addWidget(QLabel("Snapshot"))
        layout.addWidget(self._snapshot_view, 1)
        layout.addLayout(snapshot_buttons)
        layout.addWidget(self._snapshot_info)
        widget = QWidget()
        widget.setLayout(layout)
        return widget

    # Helpers

    def _log(self, message: str):
        self._log_view.appendPlainText(f"{time.strftime('%H:%M:%S')} {message}")

    @property
    def node(self) -> int:
        return self._node.value()

    @property
    def endpoint(self) -> int:
        return self._endpoint.value()

    def _update_buttons(self):
        ready = self._controller.running and not self._busy
        known = ready and self._info is not None
        streaming = self._live is not None
        self._controller_status.setText("Running" if self._controller.running else "Stopped")
        self._restart_button.setEnabled(not self._busy)
        self._tcp_server.setEnabled(not self._busy and not streaming)
        for widget in (self._method, self._passcode, self._discriminator, self._dataset, self._ssid, self._password,
                       self._bypass_attestation, self._node, self._endpoint):
            widget.setEnabled(not self._busy and not streaming)
        self._commission_button.setEnabled(ready and not streaming)
        self._read_button.setEnabled(ready and not streaming)
        self._unpair_button.setEnabled(ready and not streaming)
        self._demo_button.setEnabled(known and not streaming)
        has_video = known and self._info.has(mc.FEATURE_VIDEO)
        self._start_stream_button.setEnabled(has_video and not streaming)
        self._stop_stream_button.setEnabled(ready and streaming)
        self._resolution.setEnabled(has_video and not streaming)
        self._with_audio.setEnabled(known and self._info.has_microphone and not streaming)
        self._mute.setEnabled(known and self._info.has_microphone)
        self._snapshot_button.setEnabled(known and self._info.has(mc.FEATURE_SNAPSHOT))
        self._snapshot_transport.setEnabled(not self._busy)

    def _set_busy(self, busy: bool):
        self._busy = busy
        self._update_buttons()

    def _refresh(self):
        if self._video is not None:
            frame = self._video.latest_frame()
            if frame is not None and self._live is not None:
                self._show_video_frame(frame)
        self._update_buttons()

    def _show_video_frame(self, rgb):
        height, width, _ = rgb.shape
        image = QImage(rgb.data, width, height, 3 * width, QImage.Format_RGB888).copy()
        self._video_view.setPixmap(QPixmap.fromImage(image).scaled(self._video_view.size(), Qt.KeepAspectRatio,
                                                                   Qt.SmoothTransformation))

    def _clear_video(self):
        self._video_view.clear()
        self._video_view.setText("No video")

    def _show_info(self, info: Optional[mc.DeviceInfo]):
        if info is None:
            for label in (self._info_vendor, self._info_product, self._info_features, self._info_microphone,
                          self._info_snapshot):
                label.setText("-")
            return
        self._info_vendor.setText(info.vendor or "-")
        self._info_product.setText(info.product or "-")
        self._info_features.setText(f"{info.feature_text()} (FeatureMap 0x{info.features:X})")
        if info.has_microphone:
            mic = info.microphone
            rates = ", ".join(str(rate) for rate in mic.get("2", []))
            self._info_microphone.setText(f"{mic.get('0', '?')} channel(s), {rates} Hz")
        else:
            self._info_microphone.setText("none (video only)")
        if info.snapshot_capabilities:
            capability = info.snapshot_capabilities[0]
            resolution = capability.get("0", {})
            self._info_snapshot.setText(f"JPEG up to {resolution.get('0', '?')}x{resolution.get('1', '?')}")
        else:
            self._info_snapshot.setText("not supported" if not info.has(mc.FEATURE_SNAPSHOT) else "-")
        self._with_audio.setChecked(info.has_microphone)

    def _snapshot_resolution(self) -> Tuple[int, int]:
        if self._info and self._info.snapshot_capabilities:
            resolution = self._info.snapshot_capabilities[0].get("0", {})
            return int(resolution.get("0", 640)), int(resolution.get("1", 480))
        return 640, 480

    # Controller and media

    async def start(self):
        try:
            self._video = VideoReceiver(self._log)
            self._video.start()
            self._audio = AudioReceiver(self._log)
            self._audio.start()
        except OSError as error:
            self._log(f"Cannot receive the live view media (ports 5000/5001 in use?): {error}")
        await self._start_controller()

    async def _start_controller(self):
        self._set_busy(True)
        try:
            await self._controller.start()
            self._log("Controller ready")
        except mc.ControllerError as error:
            self._log(f"Controller not started: {error}")
        finally:
            self._set_busy(False)

    @qasync.asyncSlot()
    async def _on_restart_controller(self):
        self._live = None
        self._clear_video()
        await self._controller.stop()
        await self._start_controller()

    @qasync.asyncSlot(bool)
    async def _on_tcp_server_toggled(self, enabled: bool):
        self._controller.tcp_server = enabled
        self._log(f"Controller TCP server {'enabled' if enabled else 'disabled'}, restarting the controller")
        self._live = None
        self._clear_video()
        await self._controller.stop()
        await self._start_controller()

    async def shutdown(self):
        if self._live is not None:
            await self._release_live_view()
        await self._controller.stop()
        for receiver in (self._video, self._audio):
            if receiver is not None:
                receiver.stop()

    def closeEvent(self, event):
        asyncio.ensure_future(self._close_and_quit())
        event.ignore()
        self.hide()

    async def _close_and_quit(self):
        try:
            await asyncio.wait_for(self.shutdown(), 15)
        except Exception:
            self._controller.kill()
        QApplication.instance().quit()

    # Commissioning

    def _on_method_changed(self):
        method = self._method.currentText()
        for widget in (self._dataset_label, self._dataset):
            widget.setVisible(method == METHOD_BLE_THREAD)
        for widget in (self._ssid_label, self._ssid, self._password_label, self._password):
            widget.setVisible(method == METHOD_BLE_WIFI)

    @qasync.asyncSlot()
    async def _on_commission(self):
        method = self._method.currentText()
        if method == METHOD_BLE_THREAD and not self._dataset.text().strip():
            self._commission_status.setText(f"{FAILED} Enter the Thread operational dataset")
            return
        if method == METHOD_BLE_WIFI and not self._ssid.text():
            self._commission_status.setText(f"{FAILED} Enter the Wi-Fi SSID")
            return

        self._set_busy(True)
        self._commission_status.setText(f"Commissioning node {self.node} ({method}), this can take a minute...")
        self._info = None
        self._show_info(None)
        try:
            ok, detail = await self._commission(method)
            self._commission_status.setText(f"{PASSED if ok else FAILED} {detail}")
            if ok:
                await self._read_device()
        except mc.ControllerError as error:
            self._commission_status.setText(f"{FAILED} {error}")
        finally:
            self._set_busy(False)

    async def _commission(self, method: str) -> Tuple[bool, str]:
        passcode, discriminator = self._passcode.value(), self._discriminator.value()
        bypass = self._bypass_attestation.isChecked()
        if method == METHOD_BLE_THREAD:
            result = await self._controller.commission_ble_thread(self.node, self._dataset.text(), passcode,
                                                                  discriminator, bypass)
        elif method == METHOD_BLE_WIFI:
            result = await self._controller.commission_ble_wifi(self.node, self._ssid.text(), self._password.text(),
                                                                passcode, discriminator, bypass)
        else:
            result = await self._controller.commission_on_network(self.node, passcode, discriminator, bypass)
        if result.ok:
            return True, f"Node {self.node} commissioned"
        return False, f"Commissioning failed: {result.error} (details in {self._controller.log_path})"

    @qasync.asyncSlot()
    async def _on_read_device(self):
        self._set_busy(True)
        try:
            await self._read_device()
        except mc.ControllerError as error:
            self._commission_status.setText(f"{FAILED} {error}")
        finally:
            self._set_busy(False)

    async def _read_device(self) -> Tuple[bool, str]:
        info, error = await self._controller.read_device_info(self.node, self.endpoint)
        self._info = info
        self._show_info(info)
        if info is None:
            self._commission_status.setText(f"{FAILED} Cannot read node {self.node}: {error}")
            return False, error
        detail = f"{info.product or 'camera'}: {info.feature_text()}"
        self._commission_status.setText(f"{PASSED} Node {self.node}, {detail}")
        return True, detail

    @qasync.asyncSlot()
    async def _on_unpair(self):
        self._set_busy(True)
        try:
            result = await self._controller.unpair(self.node)
            self._commission_status.setText(f"{PASSED} Node {self.node} unpaired" if result.ok
                                            else f"{FAILED} Unpair: {result.error}")
            self._info = None
            self._show_info(None)
        except mc.ControllerError as error:
            self._commission_status.setText(f"{FAILED} {error}")
        finally:
            self._set_busy(False)

    # Live view

    async def _start_live_view(self) -> Tuple[bool, str]:
        width, height = self._resolution.currentData()
        audio_stream = None
        if self._with_audio.isChecked() and self._info.has_microphone:
            audio_stream, error = await self._controller.allocate_audio_stream(self.node, self.endpoint,
                                                                               self._info.microphone)
            if audio_stream is None:
                return False, error

        before = await self._controller.allocated_stream_ids("allocated-video-streams", self.node, self.endpoint) or []
        for receiver in (self._video, self._audio):
            if receiver is not None:
                receiver.reset()
        result = await self._controller.start_live_view(self.node, width, height, LIVE_VIEW_FRAME_RATE, audio_stream)
        if not result.ok:
            await self._release_audio(audio_stream)
            return False, f"liveview start: {result.error}"

        # The controller allocates the video stream asynchronously: find its ID.
        video_stream = None
        deadline = time.monotonic() + STREAM_ID_TIMEOUT
        while video_stream is None and time.monotonic() < deadline:
            await asyncio.sleep(1.0)
            streams = await self._controller.allocated_stream_ids("allocated-video-streams", self.node, self.endpoint)
            new = [stream for stream in (streams or []) if stream not in before]
            video_stream = new[0] if new else None
        self._live = LiveView(video_stream, audio_stream)
        if video_stream is None:
            return False, "no video stream allocated by the camera (VideoStreamAllocate rejected?)"
        return True, f"video stream {video_stream}" + (f", audio stream {audio_stream}" if audio_stream is not None else "")

    async def _wait_for_media(self, audio: bool, timeout: float) -> Tuple[bool, str]:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            video_ok = self._video is not None and self._video.frames > 0
            audio_ok = not audio or (self._audio is not None and self._audio.frames > 0)
            if video_ok and audio_ok:
                return True, f"{self._video.frames} frame(s)" + (f", {self._audio.frames} audio frame(s)" if audio else "")
            await asyncio.sleep(0.2)
        if self._video is None or self._video.frames == 0:
            packets = self._video.packets if self._video is not None else 0
            return False, f"no video frame within {timeout:.0f} s ({packets} RTP packet(s))"
        return False, f"no audio within {timeout:.0f} s ({self._audio.packets if self._audio else 0} RTP packet(s))"

    async def _stop_live_view(self) -> Tuple[bool, str]:
        live, self._live = self._live, None
        self._clear_video()
        if live is None:
            return True, "not streaming"
        error = ""
        if live.video_stream is not None:
            result = await self._controller.stop_live_view(self.node, live.video_stream)
            error = "" if result.ok else f"liveview stop: {result.error}"
        await self._release_audio(live.audio_stream)
        return not error, error or "stream released"

    async def _release_audio(self, audio_stream: Optional[int]):
        if audio_stream is not None:
            await self._controller.deallocate_audio_stream(self.node, self.endpoint, audio_stream)

    @qasync.asyncSlot()
    async def _on_start_stream(self):
        self._set_busy(True)
        self._stream_status.setText("Starting...")
        try:
            ok, detail = await self._start_live_view()
            if not ok:
                await self._stop_live_view()
                self._stream_status.setText(f"{FAILED} {detail}")
                return
            self._stream_status.setText(f"Waiting for video ({detail})...")
            audio = self._live is not None and self._live.audio_stream is not None
            ok, media = await self._wait_for_media(audio, FIRST_FRAME_TIMEOUT)
            self._stream_status.setText(f"{PASSED if ok else FAILED} {detail}: {media}")
        except mc.ControllerError as error:
            if not self._controller.running:
                self._live = None
                self._clear_video()
            self._stream_status.setText(f"{FAILED} {error}")
        finally:
            self._set_busy(False)

    @qasync.asyncSlot()
    async def _on_stop_stream(self):
        self._set_busy(True)
        try:
            ok, detail = await self._stop_live_view()
            self._stream_status.setText("Stopped" if ok else f"{FAILED} {detail}")
        except mc.ControllerError as error:
            self._stream_status.setText(f"{FAILED} {error}")
        finally:
            self._set_busy(False)

    @qasync.asyncSlot(bool)
    async def _on_mute(self, muted: bool):
        if self._audio is not None:
            self._audio.muted = muted
        if self._info is None or not self._controller.running:
            return
        try:
            result = await self._controller.set_microphone_muted(self.node, self.endpoint, muted)
            if not result.ok:
                self._log(f"MicrophoneMuted: {result.error}")
        except mc.ControllerError as error:
            self._log(str(error))

    # Snapshot

    async def _take_snapshot(self) -> Tuple[bool, str]:
        stream, error = await self._controller.ensure_snapshot_stream(self.node, self.endpoint, self._info)
        if stream is None:
            return False, error
        width, height = self._snapshot_resolution()
        started = time.monotonic()
        snapshot, error = await self._controller.capture_snapshot(self.node, self.endpoint, width, height,
                                                                  self._snapshot_transport.currentData())
        if snapshot is None:
            return False, error
        pixmap = QPixmap()
        if not pixmap.loadFromData(snapshot.image):
            return False, f"cannot decode the {len(snapshot.image)} bytes image"
        self._snapshot_view.setPixmap(pixmap.scaled(self._snapshot_view.size(), Qt.KeepAspectRatio,
                                                    Qt.SmoothTransformation))
        detail = (f"{snapshot.width}x{snapshot.height} JPEG, {len(snapshot.image)} bytes over {snapshot.transport}, "
                  f"{time.monotonic() - started:.1f} s")
        self._snapshot_info.setText(f"{PASSED} {detail}")
        return True, detail

    @qasync.asyncSlot()
    async def _on_snapshot(self):
        self._set_busy(True)
        self._snapshot_view.clear()
        self._snapshot_view.setText("Capturing...")
        self._snapshot_info.setText("")
        try:
            ok, detail = await self._take_snapshot()
            if not ok:
                self._snapshot_view.setText("No snapshot")
                self._snapshot_info.setText(f"{FAILED} {detail}")
        except mc.ControllerError as error:
            self._snapshot_info.setText(f"{FAILED} {error}")
        finally:
            self._set_busy(False)

    # Demo sequence

    @qasync.asyncSlot()
    async def _on_run_demo(self):
        self._set_busy(True)
        self._results.clear()
        self._summary.setText("Running...")
        steps: List[Tuple[str, Callable[[], Awaitable[Tuple[bool, str]]]]] = [
            ("Read device information", self._read_device),
        ]
        if self._info.has(mc.FEATURE_VIDEO):
            audio = self._info.has_microphone and self._with_audio.isChecked()
            steps += [
                ("Start live view" + (" with audio" if audio else ""), self._start_live_view),
                ("Video received" + (" and audio" if audio else ""),
                 lambda: self._wait_for_media(audio, FIRST_FRAME_TIMEOUT)),
            ]
        if self._info.has(mc.FEATURE_SNAPSHOT):
            steps.append(("Take snapshot", self._take_snapshot))
        if self._info.has(mc.FEATURE_VIDEO):
            steps.append(("Stop live view", self._stop_live_view))

        passed = 0
        try:
            for name, step in steps:
                try:
                    ok, detail = await step()
                except mc.ControllerError as error:
                    ok, detail = False, str(error)
                passed += ok
                self._add_result(StepResult(name, ok, detail))
            self._summary.setText(f"{passed} of {len(steps)} steps succeeded")
        finally:
            if self._live is not None:
                await self._release_live_view()
            self._set_busy(False)

    async def _release_live_view(self):
        """Stops the live view, if the controller is still there to do it."""
        if not self._controller.running:
            self._live = None
            self._clear_video()
            return
        try:
            await self._stop_live_view()
        except mc.ControllerError as error:
            self._live = None
            self._log(str(error))

    def _add_result(self, result: StepResult):
        item = QListWidgetItem(f"{result.name} {PASSED if result.passed else FAILED}")
        item.setToolTip(result.detail)
        if not result.passed:
            item.setText(f"{result.name} {FAILED}  ({result.detail})")
            item.setForeground(QColor("red"))
        self._results.addItem(item)
        self._results.scrollToBottom()


def main():
    parser = argparse.ArgumentParser(description="Matter camera demo controller (drives chip-camera-controller)")
    parser.add_argument("controller", help="path to the chip-camera-controller binary (examples/camera-controller)")
    parser.add_argument("--storage-directory", default=os.path.join("~", ".matter-camera-demo"),
                        help="controller storage (fabric, commissioned nodes) and log file")
    parser.add_argument("--node-id", type=int, default=1, help="node ID given to the commissioned camera")
    parser.add_argument("--endpoint", type=int, default=mc.CAMERA_ENDPOINT, help="camera endpoint of the SoC")
    parser.add_argument("--ws-port", type=int, default=mc.DEFAULT_WS_PORT, help="interactive server websocket port")
    parser.add_argument("--ble-adapter", type=int, help="Bluetooth adapter index on Linux (0 for hci0)")
    parser.add_argument("--paa-trust-store-path", help="PAA certificates used to verify the device attestation")
    parser.add_argument("--tcp-server", action="store_true",
                        help="start the controller as a TCP server (camera-initiated large payload sessions)")
    arguments = parser.parse_args()

    app = QApplication(sys.argv)
    loop = qasync.QEventLoop(app)
    asyncio.set_event_loop(loop)
    window = MainWindow(arguments)
    window.show()
    with loop:
        loop.create_task(window.start())
        try:
            loop.run_forever()
        finally:
            window._controller.kill()


if __name__ == "__main__":
    main()
