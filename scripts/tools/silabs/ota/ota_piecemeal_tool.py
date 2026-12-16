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

"""Silicon Labs Piecemeal OTA image utility.

Builds a single OTA file that can carry multiple firmware elements
(application, bootloader, secure element, …) and multiple versions of
each. Each element may be partial/delta images that only encode the
change from a prior version.

Product makers publish one bundle instead of many OTA packages. The
device selects what applies to its installed versions, transfers only
those payloads (skipping the rest), and can step through incremental
deltas to reach the latest release with less transfer time than a full
image.

Each entry may declare minimum version requirements on other elements
(for example, an application that needs a newer bootloader first).

File layout:

[ Magic Number | Version | Manifest Length | TLV1 | ... | TLVn | Image1 | ... | ImageN ]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import logging
import os
import struct
import sys
import tempfile
from dataclasses import dataclass, field
from enum import IntEnum
from typing import BinaryIO, ClassVar

import crypto_utils
import jsonschema

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "../../../../src/app"))
import ota_image_tool  # noqa: E402

PIECEMEAL_SCHEMA_PATH = os.path.join(os.path.dirname(__file__), "ota_piecemeal.schema")

log = logging.getLogger(__name__)

DEFAULT_INITIALIZATION_VECTOR = "00000010111213141516171800000000"
ENCRYPT_KEY_ENV = "OTA_PIECEMEAL_ENCRYPT_OTA_KEY"
ENCRYPT_IV_ENV = "OTA_PIECEMEAL_OTA_ENCRYPT_INIT_VECTOR"

# Keep all temporary files in a single directory for the current run.
temp_dir: tempfile.TemporaryDirectory[str] | None = None

def any_base_int(value: str) -> int:
    return int(value, 0)

def set_logger(verbose: bool) -> None:
    stdout_handler = logging.StreamHandler(stream=sys.stdout)
    logging.basicConfig(
        level=logging.DEBUG if verbose else logging.INFO,
        format="%(message)s",
        handlers=[stdout_handler],
    )

def create_temp_dir() -> str:
    """Return the per-run temp directory, creating it on first use."""
    global temp_dir
    if temp_dir is None:
        temp_dir = tempfile.TemporaryDirectory(prefix="ota_piecemeal_")
    return temp_dir.name

def cleanup_temp_dir() -> None:
    """Remove the temporary directory."""
    global temp_dir
    if temp_dir is not None:
        temp_dir.cleanup()
        temp_dir = None

class FWUTypeTags(IntEnum):
    """Firmware-update type tags carried in each TLV's `tag` field."""

    # Full update tags.
    kBootloader = 0x01
    kApplication = 0x02
    kSecureElement = 0x03
    kMatterCertificates = 0x04

    # TODO: Wire up CLI support for partial / delta firmware update tags.
    kPartialBtlr = 0x11
    kPartialApp = 0x12
    kPartialSE = 0x13

    @property
    def short_name(self) -> str:
        """CLI short name for this tag (e.g. `bl`, `app`)."""
        return {
            FWUTypeTags.kBootloader: "bl",
            FWUTypeTags.kApplication: "app",
            FWUTypeTags.kSecureElement: "se",
            FWUTypeTags.kMatterCertificates: "cert",
            FWUTypeTags.kPartialBtlr: "part_bl",
            FWUTypeTags.kPartialApp: "part_app",
            FWUTypeTags.kPartialSE: "part_se",
        }[self]

    @classmethod
    def from_short_name(cls, name: str) -> FWUTypeTags:
        """Resolve a CLI short name (e.g. `bl`, `app`) to a tag."""
        key = name.lower()
        for tag in cls:
            if tag.short_name == key:
                return tag
        raise KeyError(name)

@dataclass
class Image:
    """Firmware image blob within a file."""

    path: str
    size: int
    source_offset: int = 0

    def __bytes__(self) -> bytes:
        """Return the `size` bytes at `source_offset` in `path`."""
        with open(self.path, "rb") as f:
            f.seek(self.source_offset)
            data = f.read(self.size)
        if len(data) != self.size:
            raise ValueError(
                f"Short read from '{self.path}' at offset {self.source_offset}: "
                f"got {len(data)} bytes, expected {self.size}."
            )
        return data

    def __str__(self) -> str:
        return f"{self.path}[{self.source_offset}:{self.source_offset + self.size}]"

@dataclass
class FWUVersionDependency:
    """Requirement that must hold on the device before a parent TLV may apply.

    On the device, the firmware element identified by `tag` must already be
    installed at version >= `minimum_version`.
    """

    # tag (u8) + minimum_version (u32).
    FORMAT: ClassVar[str] = "<BI"
    SIZE: ClassVar[int] = struct.calcsize(FORMAT)

    tag: FWUTypeTags
    minimum_version: int

    def __bytes__(self) -> bytes:
        return struct.pack(self.FORMAT, int(self.tag), self.minimum_version)

    def __str__(self) -> str:
        return f"{self.tag.name} = {self.minimum_version}"

    @classmethod
    def from_bytes(cls, data: bytes, offset: int = 0) -> FWUVersionDependency:
        tag, minimum_version = struct.unpack_from(cls.FORMAT, data, offset)
        return cls(tag=FWUTypeTags(tag), minimum_version=minimum_version)

    @classmethod
    def from_file(cls, file: BinaryIO) -> FWUVersionDependency:
        """Parse one dependency from the current position in `file`."""
        data = file.read(cls.SIZE)
        if len(data) < cls.SIZE:
            raise ValueError("Truncated FWUVersionDependency.")
        return cls.from_bytes(data)

@dataclass
class FWUHeaderTlv:
    """Firmware update entry in the manifest.

    `length` is the image payload size in bytes.
    `image` locates the payload on disk (`source_offset` is where to read).
    `ota_offset` is the byte offset of the TLV image in the Matter OTA file.
    `dependencies` are the optional requirements for this TLV to apply.
    """

    # tag (u8) + length (u32) + version (u32) + ota_offset (u32) + dependency_count (u8).
    FIXED_FORMAT: ClassVar[str] = "<BIIIB"
    FIXED_SIZE: ClassVar[int] = struct.calcsize(FIXED_FORMAT)

    tag: FWUTypeTags
    length: int
    version: int
    image: Image
    # Set by OTAFileManifest.apply_layout()
    ota_offset: int = 0
    dependencies: list[FWUVersionDependency] = field(default_factory=list)

    @property
    def dependency_count(self) -> int:
        return len(self.dependencies)

    @property
    def descriptor_size(self) -> int:
        return self.FIXED_SIZE + self.dependency_count * FWUVersionDependency.SIZE

    def __bytes__(self) -> bytes:
        return struct.pack(
            self.FIXED_FORMAT,
            int(self.tag),
            self.length,
            self.version,
            self.ota_offset,
            self.dependency_count,
        ) + b"".join(bytes(dependency) for dependency in self.dependencies)

    @classmethod
    def from_file(cls, file: BinaryIO) -> FWUHeaderTlv:
        """Parse one TLV descriptor from the current position in `file`."""
        offset = file.tell()
        fixed = file.read(cls.FIXED_SIZE)
        if len(fixed) < cls.FIXED_SIZE:
            raise ValueError(f"Truncated TLV fixed fields at offset {offset}.")

        tag_value, length, tlv_version, ota_offset, dependency_count = struct.unpack(
            cls.FIXED_FORMAT, fixed
        )

        try:
            tag = FWUTypeTags(tag_value)
        except ValueError as err:
            raise ValueError(f"Unknown FWUTypeTags value 0x{tag_value:02X} at offset {offset}.") from err

        dependencies = [FWUVersionDependency.from_file(file) for _ in range(dependency_count)]
        return cls(
            tag=tag,
            length=length,
            version=tlv_version,
            image=Image(path=file.name, source_offset=ota_offset, size=length),
            ota_offset=ota_offset,
            dependencies=dependencies,
        )

    def __str__(self) -> str:
        lines = [
            f"length:     {self.length}",
            f"version:    {self.version}",
            f"ota_offset: {self.ota_offset}",
        ]
        if self.dependencies:
            lines.append("dependencies:")
            lines.extend(f"  - {dep}" for dep in self.dependencies)
        else:
            lines.append("dependencies:  []")
        return "\n".join(lines)

@dataclass
class OTAFileManifest:
    """Top-level Piecemeal OTA file manifest.

    Starts at the first byte of the OTA file and extends through
    `manifest_len`. TLVs live in `fwu_tlvs[tag]`; wire order is increasing
    tag value.
    """

    # magic (u32) + version (u32) + manifest_len (u16).
    HEADER_FORMAT: ClassVar[str] = "<IIH"
    HEADER_SIZE: ClassVar[int] = struct.calcsize(HEADER_FORMAT)
    # Bytes spelling "SLFU" — identifies a Silabs FWU bundle OTA file.
    MULTI_FWU_ID: ClassVar[int] = 0x55464C53
    FORMAT_VERSION: ClassVar[int] = 1

    manifest_len: int = HEADER_SIZE

    fwu_tlvs: dict[FWUTypeTags, list[FWUHeaderTlv]] = field(default_factory=dict)

    def tlvs(self) -> list[FWUHeaderTlv]:
        return [tlv for entries in self.fwu_tlvs.values() for tlv in entries]

    def add(self, tlv: FWUHeaderTlv) -> None:
        """Add `tlv` under its tag group, keeping tag keys in numeric order."""
        for existing in self.fwu_tlvs.get(tlv.tag, []):
            if existing.version == tlv.version:
                raise ValueError(
                    f"Duplicate {tlv.tag.name} version {tlv.version}: "
                    "each tag/version pair may appear at most once."
                )

        self.manifest_len += tlv.descriptor_size

        if tlv.tag in self.fwu_tlvs:
            self.fwu_tlvs[tlv.tag].append(tlv)
            return
        self.fwu_tlvs[tlv.tag] = [tlv]
        self.fwu_tlvs = dict(sorted(self.fwu_tlvs.items(), key=lambda item: item[0].value))

    def apply_layout(self, matter_header_size: int) -> None:
        """Set each TLV ota_offset for the final Matter OTA file."""
        offset = matter_header_size + self.manifest_len
        for tlv in self.tlvs():
            tlv.ota_offset = offset
            offset += tlv.length

    def __bytes__(self) -> bytes:
        """Callers must run `apply_layout` first so ota_offset values are set."""
        body = b"".join(bytes(tlv) for tlv in self.tlvs())
        return struct.pack(
            self.HEADER_FORMAT,
            self.MULTI_FWU_ID,
            self.FORMAT_VERSION,
            self.manifest_len,
        ) + body

    def __str__(self) -> str:
        lines = [
            "OTAFileManifest:",
            f"  multi_fwu_id: 0x{self.MULTI_FWU_ID:08X}",
            f"  version:      {self.FORMAT_VERSION}",
            f"  manifest_len: {self.manifest_len}",
        ]

        for tag, entries in self.fwu_tlvs.items():
            if not entries:
                continue
            lines.append(f"  {tag.name}:")
            for index, tlv in enumerate(entries):
                lines.append(f"    [{index}]:")
                lines.extend(f"      {line}" for line in str(tlv).splitlines())

        return "\n".join(lines)

    @classmethod
    def from_file(cls, file: BinaryIO) -> OTAFileManifest:
        """Parse an OTAFileManifest from the current position in `file`."""
        piecemeal_base = file.tell()
        path = file.name
        file_size = os.path.getsize(path)

        file_header = file.read(cls.HEADER_SIZE)
        if len(file_header) < cls.HEADER_SIZE:
            raise ValueError(
                f"Payload too short for piecemeal header ({len(file_header)} < {cls.HEADER_SIZE})."
            )

        multi_fwu_id, version, manifest_len = struct.unpack(cls.HEADER_FORMAT, file_header)
        if multi_fwu_id != cls.MULTI_FWU_ID:
            raise ValueError(
                f"Not a Silabs piecemeal payload (magic 0x{multi_fwu_id:08X}, "
                f"expected 0x{cls.MULTI_FWU_ID:08X})."
            )
        if version != cls.FORMAT_VERSION:
            raise ValueError(
                f"Unsupported piecemeal manifest version {version}, "
                f"expected {cls.FORMAT_VERSION}."
            )
        if manifest_len < cls.HEADER_SIZE:
            raise ValueError(f"Invalid manifest_len {manifest_len}.")

        manifest_end = piecemeal_base + manifest_len
        if manifest_end > file_size:
            raise ValueError(
                f"Invalid manifest_len {manifest_len} for file size {file_size} "
                f"(piecemeal starts at {piecemeal_base})."
            )

        manifest = cls()
        previous_tag: FWUTypeTags | None = None
        while file.tell() < manifest_end:
            tlv = FWUHeaderTlv.from_file(file)
            if file.tell() > manifest_end:
                raise ValueError(
                    f"TLV extends past manifest_len ({file.tell() - piecemeal_base} > {manifest_len})."
                )
            if previous_tag is not None and tlv.tag.value < previous_tag.value:
                raise ValueError(
                    f"Malformed input Piecemeal OTA file. TLV tags must be grouped in increasing order "
                    f"(saw {tlv.tag.name} after {previous_tag.name})."
                )

            image_end = tlv.image.source_offset + tlv.image.size
            if tlv.image.source_offset < manifest_end or image_end > file_size:
                raise ValueError(
                    f"TLV {tlv.tag.name} image range [{tlv.image.source_offset}, {image_end}) is "
                    f"outside '{path}' (size {file_size}, manifest ends at {manifest_end})."
                )

            previous_tag = tlv.tag
            manifest.add(tlv)

        if manifest.manifest_len != manifest_len:
            raise ValueError(
                f"Manifest parse ended at {manifest.manifest_len}, "
                f"expected manifest_len {manifest_len}."
            )
        return manifest

def _matter_payload_offset(path: str) -> int:
    """Byte offset of the piecemeal payload inside a Matter OTA image."""

    class _ImageArgs:
        pass

    header_args = _ImageArgs()
    header_args.image_file = path
    return ota_image_tool.full_header_size(header_args)

def _matter_header_size(args: argparse.Namespace, payload_size: int) -> int:
    """Byte length of the Matter OTA header for `args` and `payload_size`."""
    # Digest value is discarded, we just need to keep its size in mind when computing the header size.
    digest_size = hashlib.new(args.digest_algorithm).digest_size
    header_tlv = ota_image_tool.generate_header_tlv(args, payload_size, bytes(digest_size))
    return struct.calcsize(ota_image_tool.FIXED_HEADER_FORMAT) + len(header_tlv)

def parse_manifest(path: str) -> OTAFileManifest:
    """Build an OTAFileManifest from a Matter OTA Piecemeal image."""
    with open(path, "rb") as f:
        # Discard the Matter OTA header
        f.seek(_matter_payload_offset(path))
        return OTAFileManifest.from_file(f)

def fill_matter_ota_header_args_from_file(args: argparse.Namespace, path: str) -> None:
    """Fetch Matter OTA header attributes from a file at the specified path."""
    class _ImageArgs:
        pass

    header_args = _ImageArgs()
    header_args.image_file = path
    _magic, _total_size, _header_size, header_tlv = ota_image_tool.parse_header(header_args)

    if getattr(args, "vendor_id", None) is None:
        args.vendor_id = header_tlv[ota_image_tool.HeaderTag.VENDOR_ID]
    if getattr(args, "product_id", None) is None:
        args.product_id = header_tlv[ota_image_tool.HeaderTag.PRODUCT_ID]
    if getattr(args, "digest_algorithm", None) is None:
        digest_type = header_tlv[ota_image_tool.HeaderTag.DIGEST_TYPE]
        args.digest_algorithm = next(
            key for key, value in ota_image_tool.DIGEST_ALGORITHM_ID.items() if value == digest_type
        )
    if getattr(args, "min_version", None) is None and ota_image_tool.HeaderTag.MIN_VERSION in header_tlv:
        args.min_version = header_tlv[ota_image_tool.HeaderTag.MIN_VERSION]
    if getattr(args, "max_version", None) is None and ota_image_tool.HeaderTag.MAX_VERSION in header_tlv:
        args.max_version = header_tlv[ota_image_tool.HeaderTag.MAX_VERSION]
    if getattr(args, "release_notes", None) is None and ota_image_tool.HeaderTag.RELEASE_NOTES_URL in header_tlv:
        args.release_notes = header_tlv[ota_image_tool.HeaderTag.RELEASE_NOTES_URL]

def parse_cli_dependencies(deps_str: str | None) -> list[FWUVersionDependency]:
    """Parse a comma-separated `tag=version` list into FWUVersionDependency entries."""
    if not deps_str:
        return []

    dependencies_by_tag: dict[FWUTypeTags, int] = {}
    for item in deps_str.split(","):
        try:
            tag_name, version_str = (part.strip() for part in item.split("=", 1))
            tag = FWUTypeTags.from_short_name(tag_name)
            minimum_version = any_base_int(version_str)
        except (ValueError, KeyError) as err:
            known_tags = ", ".join(tag.short_name for tag in FWUTypeTags)
            raise ValueError(
                f"Invalid dependency format '{item.strip()}': expected '<tag>=<version>' "
                f"(e.g. bl=2,app=0x25). Tags: {known_tags}."
            ) from err

        if tag in dependencies_by_tag:
            raise ValueError(
                f"Duplicate dependency tag '{tag_name}' in '{deps_str}'. "
                "Each tag may appear at most once per image."
            )
        dependencies_by_tag[tag] = minimum_version

    return [
        FWUVersionDependency(tag=tag, minimum_version=version)
        for tag, version in dependencies_by_tag.items()
    ]

def parse_cli_image_input(entry: list[str]) -> tuple[str, int, list[FWUVersionDependency]]:
    """Parse one -app/-bl value list: FILE VERSION [REQUIREMENTS]."""
    if len(entry) not in (2, 3):
        raise ValueError(
            f"Expected FILE VERSION [REQUIREMENTS], got {len(entry)} value(s): {entry}."
        )

    path = entry[0]
    try:
        version = any_base_int(entry[1])
    except ValueError as err:
        raise ValueError(f"Invalid version '{entry[1]}'.") from err

    dependencies = parse_cli_dependencies(entry[2] if len(entry) == 3 else None)
    return path, version, dependencies

def encrypt_image_payload(
    input_path: str, ota_key: str, iv: str, output_name: str
) -> tuple[str, int]:
    """AES-encrypt the image at `input_path` into a temp file named `output_name`.

    Only the firmware image payload is encrypted; manifest and TLV descriptors
    stay plaintext. Returns `(output_path, ciphertext_size)` including PKCS#7
    padding in the size.
    """
    with open(input_path, "rb") as payload_file:
        plaintext = payload_file.read()
    encrypted = crypto_utils.encryptData(plaintext, ota_key, iv)
    ciphertext = bytes(ord(byte) for byte in encrypted)
    output_path = os.path.join(create_temp_dir(), output_name)
    with open(output_path, "wb") as out_file:
        out_file.write(ciphertext)
    return output_path, len(ciphertext)

def add_json_firmware_entries(manifest: OTAFileManifest, args: argparse.Namespace) -> None:
    """Load, schema-validate, and add firmware entries from args.json onto `manifest`.

    When an encrypt key is set (CLI or env), newly added image payloads are
    encrypted before they are attached, so the TLV points to the encrypted
    payload on disk.
    """
    json_path = args.json
    encrypt_key = getattr(args, "encrypt_ota_key", None) or os.environ.get(ENCRYPT_KEY_ENV)
    encrypt_iv = (
        getattr(args, "encrypt_init_vector", None)
        or os.environ.get(ENCRYPT_IV_ENV)
        or DEFAULT_INITIALIZATION_VECTOR
    )
    encrypt_payloads = encrypt_key is not None and args.subcommand != "show"
    if encrypt_payloads:
        log.info("Image encryption enabled")

    with open(json_path, encoding="utf-8") as json_file:
        data = json.load(json_file)
    with open(PIECEMEAL_SCHEMA_PATH, encoding="utf-8") as schema_file:
        schema = json.load(schema_file)
    try:
        jsonschema.validate(instance=data, schema=schema)
    except jsonschema.ValidationError as err:
        raise ValueError(f"Invalid Piecemeal OTA JSON '{json_path}': {err.message}") from err

    base_dir = os.path.dirname(os.path.abspath(json_path))
    for index, entry in enumerate(data["HeaderTLVs"]):
        try:
            tag = FWUTypeTags.from_short_name(entry["tag"])
            version = int(entry["version"])

            # FW path can be relative to JSON or absolute
            path = entry["path"]
            if not os.path.isabs(path):
                path = os.path.normpath(os.path.join(base_dir, path))

            dependencies = [
                FWUVersionDependency(
                    tag=FWUTypeTags.from_short_name(dep["tag"]),
                    minimum_version=int(dep["minimum_version"]),
                )
                for dep in entry.get("dependencies", [])
            ]

            size = os.path.getsize(path)
            if encrypt_payloads:
                path, size = encrypt_image_payload(
                    path,
                    encrypt_key,
                    encrypt_iv,
                    f"ota_temp_piecemeal_{tag.short_name}_{version}_encrypt.bin",
                )

            manifest.add(
                FWUHeaderTlv(
                    tag=tag,
                    length=size,
                    version=version,
                    image=Image(path=path, size=size),
                    dependencies=dependencies,
                )
            )
        except (ValueError, OSError, AssertionError, KeyError) as err:
            raise ValueError(f"Invalid JSON HeaderTLVs[{index}]: {err}") from err

def add_cli_firmware_entries(manifest: OTAFileManifest, args: argparse.Namespace) -> None:
    """Add CLI firmware inputs (-bl/-app/-se/-cert) onto `manifest`.

    When an encrypt key is set (CLI or env), newly added image payloads are
    encrypted before they are attached, so the TLV points to the encrypted
    payload on disk.
    """
    encrypt_key = getattr(args, "encrypt_ota_key", None) or os.environ.get(ENCRYPT_KEY_ENV)
    encrypt_iv = (
        getattr(args, "encrypt_init_vector", None)
        or os.environ.get(ENCRYPT_IV_ENV)
        or DEFAULT_INITIALIZATION_VECTOR
    )
    if encrypt_key is not None:
        log.info("Image encryption enabled")

    option_entries = (
        ("-bl", FWUTypeTags.kBootloader, args.bl_input_file),
        ("-app", FWUTypeTags.kApplication, args.app_input_file),
        ("-se", FWUTypeTags.kSecureElement, args.se_input_file),
        ("-cert", FWUTypeTags.kMatterCertificates, args.cert_input_file),
    )
    for option, tag, entries in option_entries:
        for entry in entries or []:
            try:
                path, version, dependencies = parse_cli_image_input(entry)
                size = os.path.getsize(path)
                if encrypt_key is not None:
                    path, size = encrypt_image_payload(
                        path,
                        encrypt_key,
                        encrypt_iv,
                        f"ota_temp_piecemeal_{tag.short_name}_{version}_encrypt.bin",
                    )

                manifest.add(
                    FWUHeaderTlv(
                        tag=tag,
                        length=size,
                        version=version,
                        image=Image(path=path, size=size),
                        dependencies=dependencies,
                    )
                )
            except (ValueError, OSError, AssertionError) as err:
                raise ValueError(f"Invalid {option}: {err}") from err

def create_manifest(args: argparse.Namespace) -> OTAFileManifest:
    """Build an OTAFileManifest from create-command options and optional JSON."""
    manifest = OTAFileManifest()
    add_cli_firmware_entries(manifest, args)
    if args.json is not None:
        add_json_firmware_entries(manifest, args)
    return manifest

def create_piecemeal_ota(manifest: OTAFileManifest) -> str:
    """Build temporary piecemeal OTA file: manifest header, TLVs, then image payloads."""
    tlvs = manifest.tlvs()
    for tlv in tlvs:
        if tlv.length == 0 or tlv.image.size != tlv.length:
            raise ValueError(
                f"TLV {tlv.tag.name} length {tlv.length} does not match image size {tlv.image.size}."
            )

    piecemeal_temp_path = os.path.join(create_temp_dir(), "ota_temp_piecemeal.bin")
    with open(piecemeal_temp_path, "wb") as out_file:
        out_file.write(bytes(manifest))
        for tlv in tlvs:
            out_file.write(bytes(tlv.image))

    return piecemeal_temp_path

def common_parser() -> argparse.ArgumentParser:
    """Parent parser for options shared by the top-level tool and all subcommands."""
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="Print verbose output.",
    )
    return parser

def json_parser() -> argparse.ArgumentParser:
    """Parent parser for --json (create, modify, show)."""
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "--json",
        metavar="PATH",
        help="Path to a JSON file describing Piecemeal inputs",
    )
    return parser

def output_paths_parser() -> argparse.ArgumentParser:
    """Parent parser for -o/-d shared by create and modify.

    Paths are named options (not positionals) so -app/-bl/-se/-cert with
    nargs='+' cannot consume them.
    """
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "-o",
        "--output",
        dest="output_file",
        required=True,
        metavar="PATH",
        help="Path to the output Piecemeal OTA file",
    )
    parser.add_argument(
        "-d",
        "--output-dir",
        metavar="DIR",
        help=(
            "Directory for output files. Relative output paths are resolved under this "
            "directory."
        ),
    )
    return parser

def firmware_input_parser() -> argparse.ArgumentParser:
    """Parent parser for -app/-bl/-se/-cert shared by create and modify."""
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "-app",
        "--app-input-file",
        nargs="+",
        metavar="ARG",
        action="append",
        default=[],
        help=(
            "Application image: FILE VERSION [REQUIREMENTS]. "
            "REQUIREMENTS is a comma-separated tag=version list "
            "(e.g. bl=2,se=0x3). Tags: bl, app, se, cert. "
            "Each tag may appear at most once. May be repeated."
        ),
    )
    parser.add_argument(
        "-bl",
        "--bl-input-file",
        nargs="+",
        metavar="ARG",
        action="append",
        default=[],
        help=(
            "Bootloader image: FILE VERSION [REQUIREMENTS]. "
            "REQUIREMENTS is a comma-separated tag=version list "
            "(e.g. app=0x25). Tags: bl, app, se, cert. "
            "Each tag may appear at most once. May be repeated."
        ),
    )
    parser.add_argument(
        "-se",
        "--se-input-file",
        nargs="+",
        metavar="ARG",
        action="append",
        default=[],
        help=(
            "Secure element image: FILE VERSION [REQUIREMENTS]. "
            "REQUIREMENTS is a comma-separated tag=version list "
            "(e.g. bl=2). Tags: bl, app, se, cert. "
            "Each tag may appear at most once. May be repeated."
        ),
    )
    parser.add_argument(
        "-cert",
        "--cert-input-file",
        nargs="+",
        metavar="ARG",
        action="append",
        default=[],
        help=(
            "Matter certificates image: FILE VERSION [REQUIREMENTS]. "
            "REQUIREMENTS is a comma-separated tag=version list "
            "(e.g. app=1). Tags: bl, app, se, cert. "
            "Each tag may appear at most once. May be repeated."
        ),
    )
    return parser

def matter_ota_parser(*, create: bool = False) -> argparse.ArgumentParser:
    """Parent parser for Matter OTA header fields shared by create and modify.

    `-vn` / `-vs` are always required. `-v` / `-p` / `-da` are required for
    create, and optional for modify (filled from the source image when omitted).
    `-mi` / `-ma` / `-rn` are always optional.
    """
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "-vn",
        "--version",
        type=any_base_int,
        required=True,
        help="Software version (numeric)",
    )
    parser.add_argument(
        "-vs",
        "--version-str",
        required=True,
        help="Software version (string)",
    )
    parser.add_argument(
        "-v",
        "--vendor-id",
        type=any_base_int,
        required=create,
        help="Vendor ID",
    )
    parser.add_argument(
        "-p",
        "--product-id",
        type=any_base_int,
        required=create,
        help="Product ID",
    )
    parser.add_argument(
        "-da",
        "--digest-algorithm",
        choices=sorted(ota_image_tool.DIGEST_ALL_ALGORITHMS),
        required=create,
        help="Digest algorithm",
    )
    parser.add_argument(
        "-mi",
        "--min-version",
        type=any_base_int,
        help="Minimum software version that can be updated to this image",
    )
    parser.add_argument(
        "-ma",
        "--max-version",
        type=any_base_int,
        help="Maximum software version that can be updated to this image",
    )
    parser.add_argument("-rn", "--release-notes", help="Release note URL")
    return parser

def encryption_parser() -> argparse.ArgumentParser:
    """Parent parser for encryption options shared by create and modify."""
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument(
        "--encrypt-ota-key",
        type=str,
        metavar="KEY",
        help=(
            "AES key (32 hex chars = 16 bytes) used to encrypt newly added firmware "
            "images. Falls back to env "
            f"{ENCRYPT_KEY_ENV}. Prefer the env var over the CLI so the key is not "
            "visible in process listings. On modify, payloads already in the input "
            "OTA file are copied as-is."
        ),
    )
    parser.add_argument(
        "--encrypt-init-vector",
        type=str,
        metavar="INIT_VECTOR",
        help=(
            "AES initialization vector (32 hex chars = 16 bytes). Can be set using the "
            f"{ENCRYPT_IV_ENV} environment variable. Defaults to {DEFAULT_INITIALIZATION_VECTOR} "
            "if not set."
        ),
    )
    return parser

def write_piecemeal_ota(args: argparse.Namespace, manifest: OTAFileManifest) -> None:
    """Write the Matter OTA Header, Piecemeal OTA manifest and image payloads to the output file."""
    if args.output_dir is not None:
        os.makedirs(args.output_dir, exist_ok=True)
        if not os.path.isabs(args.output_file):
            args.output_file = os.path.join(args.output_dir, args.output_file)

    ota_image_tool.validate_header_attributes(args)
    payload_size = manifest.manifest_len + sum(tlv.length for tlv in manifest.tlvs())
    matter_header_size = _matter_header_size(args, payload_size)
    manifest.apply_layout(matter_header_size)

    try:
        piecemeal_temp_path = create_piecemeal_ota(manifest)
        log.debug("%s", manifest)
        args.input_files = [piecemeal_temp_path]
        ota_image_tool.generate_image(args)
    finally:
        cleanup_temp_dir()

def extract_images(path: str, output_dir: str | None) -> None:
    """Parse a Piecemeal OTA and write each TLV image to its own file.

    Note: Encrypted payloads are written as ciphertext.
    """
    manifest = parse_manifest(path)

    tlvs = manifest.tlvs()
    if not tlvs:
        raise ValueError("Source image has no firmware TLVs to extract.")

    out_dir = output_dir or os.path.dirname(os.path.abspath(path))
    os.makedirs(out_dir, exist_ok=True)
    prefix = os.path.splitext(os.path.basename(path))[0]

    for tlv in tlvs:
        tag_name = tlv.tag.short_name
        out_path = os.path.join(out_dir, f"{prefix}_{tag_name}_v{tlv.version}.bin")
        payload = bytes(tlv.image)
        with open(out_path, "wb") as out_file:
            out_file.write(payload)
        log.info("Wrote %s (%d bytes)", out_path, len(payload))

def add_create_parser(subcommands, common: argparse.ArgumentParser) -> None:
    """Register the create subcommand."""
    subcommands.add_parser(
        "create",
        help="Create a Piecemeal OTA image",
        parents=[
            common,
            matter_ota_parser(create=True),
            json_parser(),
            output_paths_parser(),
            firmware_input_parser(),
            encryption_parser(),
        ],
    )

def add_modify_parser(subcommands, common: argparse.ArgumentParser) -> None:
    """Register the modify subcommand."""
    modify_parser = subcommands.add_parser(
        "modify",
        help="Add firmware TLVs to an existing Piecemeal OTA image",
        parents=[
            common,
            matter_ota_parser(),
            json_parser(),
            output_paths_parser(),
            firmware_input_parser(),
            encryption_parser(),
        ],
    )
    modify_parser.add_argument(
        "-i",
        "--input",
        dest="input_file",
        required=True,
        metavar="PATH",
        help="Path to the source Piecemeal OTA image",
    )

def add_show_parser(subcommands, common: argparse.ArgumentParser) -> None:
    """Register the show subcommand."""
    show_parser = subcommands.add_parser(
        "show",
        help="Show Matter OTA header and Piecemeal manifest, or a JSON description",
        parents=[common, json_parser()],
    )
    show_parser.add_argument(
        "image_file",
        nargs="?",
        help="Path to Piecemeal OTA image file (omit when using --json)",
    )

def add_extract_parser(subcommands, common: argparse.ArgumentParser) -> None:
    """Register the extract subcommand."""
    extract_parser = subcommands.add_parser(
        "extract",
        help=(
            "Extract firmware image payloads from a Piecemeal OTA file "
            "(encrypted payloads are written as ciphertext)"
        ),
        parents=[common],
    )
    extract_parser.add_argument(
        "image_file",
        help="Path to Piecemeal OTA image file",
    )
    extract_parser.add_argument(
        "-d",
        "--output-dir",
        metavar="DIR",
        help="Directory for extracted files. Defaults to the input file's directory.",
    )

def main(argv: list[str] | None = None) -> None:
    common = common_parser()
    parser = argparse.ArgumentParser(
        description="Silicon Labs Piecemeal OTA (multi-version multi-processor) image utility",
        parents=[common],
    )
    subcommands = parser.add_subparsers(dest="subcommand", title="valid subcommands", required=True)
    add_create_parser(subcommands, common)
    add_modify_parser(subcommands, common)
    add_show_parser(subcommands, common)
    add_extract_parser(subcommands, common)

    args = parser.parse_args(argv)
    set_logger(args.verbose)

    try:
        if args.subcommand == "create":
            manifest = create_manifest(args)
            if not manifest.tlvs():
                raise ValueError(
                    "Please specify at least one input option "
                    "(e.g. -app, -bl, -se, -cert, or --json)."
                )
            write_piecemeal_ota(args, manifest)

        elif args.subcommand == "modify":
            manifest = parse_manifest(args.input_file)
            add_cli_firmware_entries(manifest, args)
            if args.json is not None:
                add_json_firmware_entries(manifest, args)
            if not manifest.tlvs():
                raise ValueError(
                    "Source image has no TLVs and no firmware inputs were provided "
                    "(e.g. -app, -bl, -se, -cert, or --json)."
                )
            fill_matter_ota_header_args_from_file(args, args.input_file)
            write_piecemeal_ota(args, manifest)

        elif args.subcommand == "show":
            if args.json is not None:
                manifest = OTAFileManifest()
                add_json_firmware_entries(manifest, args)
                log.info("%s", manifest)
            elif args.image_file is not None:
                ota_image_tool.show_header(args)
                manifest = parse_manifest(args.image_file)
                log.info("%s", manifest)
            else:
                raise ValueError("show requires an image_file or --json.")

        elif args.subcommand == "extract":
            extract_images(args.image_file, args.output_dir)

    except Exception as err:
        log.error("%s", err)
        sys.exit(1)

if __name__ == "__main__":
    main()
