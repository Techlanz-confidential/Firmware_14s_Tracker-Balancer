#!/usr/bin/env python3
"""
TI CC2340 OAD (Over-Air Download) Firmware Updater
===================================================
On-chip OAD updater for CC2340R5 using BLE (bleak).

Single-phase A/B protocol:
  Connect to the running BMS app
  Send image header to the full OAD service
  Transfer the candidate image into the secondary bank
  Enable the image and let the device reboot through MCUboot

Usage:
    python oad_updater.py

Requirements:
    pip install bleak cryptography
"""
import tkinter as tk
from tkinter import ttk, filedialog, messagebox
import asyncio
import threading
import struct
import time
import os
import hashlib
from datetime import datetime
from queue import Queue, Empty

try:
    from bleak import BleakClient, BleakScanner, BleakGATTCharacteristic
except ImportError:
    print("Error: bleak library not installed. Run: pip install bleak")
    exit(1)

try:
    from cryptography.hazmat.primitives.asymmetric import ec, utils
    from cryptography.hazmat.primitives import hashes, serialization
    HAS_CRYPTO = True
except ImportError:
    HAS_CRYPTO = False
    print("Warning: cryptography not installed. Signing disabled. Run: pip install cryptography")

def resolve_default_signing_key():
    """
    Locate the L2 Firmware signing key.
    Priority: project's own tools/private_p256.pem (our custom AWS key),
    then the TI SDK default (only if the project key is missing).
    """
    # 1. Project-local key (must match MCUBoot root_pub_der_default)
    project_key = os.path.join(os.path.dirname(__file__), "tools", "private_p256.pem")
    if os.path.exists(project_key):
        return project_key

    # 2. Fall back to TI SDK default (WARNING: public key, dev only)
    candidates = []
    sdk_dir = os.environ.get("COM_TI_SIMPLELINK_LOWPOWER_F3_SDK_INSTALL_DIR")
    if sdk_dir:
        candidates.append(os.path.join(sdk_dir, "source", "third_party",
                                       "mcuboot", "root-ec-p256.pem"))
    candidates.append(
        os.path.join("C:\\ti", "simplelink_lowpower_f3_sdk_9_14_00_41",
                     "source", "third_party", "mcuboot", "root-ec-p256.pem")
    )
    for candidate in candidates:
        if os.path.exists(candidate):
            print(f"WARNING: Using TI SDK default signing key: {candidate}")
            print("         This key is public/insecure. Use tools/private_p256.pem for production.")
            return candidate

    return None


def resolve_key_rotation_root_pem():
    """
    L1 root public PEM for local verify of key-rotation packets.
    Must match tools/root_public_key.h (ROOT_PUBLIC_KEY) compiled into the app —
    NOT tools/public_p256.pem (that is the L2 firmware / OAD key).
    """
    tools_dir = os.path.join(os.path.dirname(__file__), "tools")
    env_p = (os.environ.get("KEY_ROT_ROOT_PUBLIC_PEM") or "").strip()
    if env_p and os.path.isfile(env_p):
        return env_p
    for name in ("root_public_key.pem", "root_l1_public_TEST.pem"):
        p = os.path.join(tools_dir, name)
        if os.path.isfile(p):
            return p
    return None


# Use the same signing key that MCUboot trusts.
DEFAULT_SIGNING_KEY = resolve_default_signing_key()


def resolve_oad_signing_key():
    """
    Private key for OAD image signing / re-signing in this tool.
    After BLE key rotation, KEY_STORE holds the new L2 public key — use the matching
    private PEM via OAD_SIGNING_KEY or FIRMWARE_SIGNING_KEY (same as ccs_build_version.py).
    """
    env = (os.environ.get("OAD_SIGNING_KEY") or os.environ.get("FIRMWARE_SIGNING_KEY") or "").strip()
    if env and os.path.isfile(env):
        return env
    return DEFAULT_SIGNING_KEY


# MCUBoot TLV constants for signing
IMAGE_TLV_INFO_MAGIC_VAL = 0x6907
IMAGE_TLV_SHA256_TYPE    = 0x0010
IMAGE_TLV_KEYHASH_TYPE   = 0x0001
IMAGE_TLV_ECDSA256_TYPE  = 0x0022

# ==============================================================================
# TI OAD BLE UUIDs (from SDK source: oad_service.h / oad_reset_service.h)
# ==============================================================================

# Legacy reset-only OAD service. Kept only so the tool can detect boards that
# are still running the older persistent-app architecture.
OAD_RESET_SERVICE_UUID = "f000ffd0-0451-4000-b000-000000000000"
OAD_RESET_CHAR_UUID    = "f000ffd1-0451-4000-b000-000000000000"

# Full OAD service exposed directly by the running BMS application
OAD_SERVICE_UUID       = "f000ffc0-0451-4000-b000-000000000000"
OAD_IMG_IDENTIFY_UUID  = "f000ffc1-0451-4000-b000-000000000000"
OAD_IMG_BLOCK_UUID     = "f000ffc2-0451-4000-b000-000000000000"
OAD_EXT_CTRL_UUID      = "f000ffc5-0451-4000-b000-000000000000"

# ==============================================================================
# Key Rotation BLE UUIDs  (key_rotation_service.c)
# ==============================================================================
KEY_ROT_SERVICE_UUID   = "f000ffb0-0451-4000-b000-000000000000"
KEY_ROT_DATA_UUID      = "f000ffb1-0451-4000-b000-000000000000"   # Write
KEY_ROT_STATUS_UUID    = "f000ffb2-0451-4000-b000-000000000000"   # Notify

# key_rotation.h  KeyRotationResult_e
KEY_ROT_RESULTS = {
    0x00: ("OK",      "New key accepted. It waits for an image signed with it."),
    0x01: ("ARG",     "Packet too short or null pointer."),
    0x02: ("SEQ",     "Anti-rollback: keyVersion <= stored sequence."),
    0x03: ("SIG",     "ECDSA signature verification failed (wrong root key?)."),
    0x04: ("STORE",   "Flash write to KEY_STORE failed."),
    0x05: ("POLICY",  "BMS not in standby / SOC < 30% / active faults."),
}

# key_rotation.h: KEY_ROT_MIN_PACKET (68-byte signed region + min DER sig)
KEY_ROT_MIN_PACKET = 76

# ==============================================================================
# OAD Protocol Constants
# ==============================================================================

OAD_RESET_CMD_START    = 0x01
OAD_BLOCK_SIZE         = 236      # Image payload bytes per block (240 - 4 byte header)
OAD_FULL_BLOCK_SIZE    = 240      # Total write size (4-byte blk num + 236 payload)
OAD_IMG_HDR_SIZE       = 32       # MCUBoot image_header struct size
IMAGE_MAGIC            = 0x96F3B83D

# Extended Control opcodes
EXT_CTRL_GET_BLK_SZ   = 0x01
EXT_CTRL_START_OAD    = 0x03
EXT_CTRL_ENABLE_IMG   = 0x04
EXT_CTRL_CANCEL_OAD   = 0x05
EXT_CTRL_GET_SW_VER   = 0x07
EXT_CTRL_BLK_RSP_NOTIF = 0x12

# Status codes
OAD_SUCCESS            = 0x00
OAD_DL_COMPLETE        = 0x0E
OAD_CCCD_NOT_ENABLED   = 0x0F

# Timeouts
SCAN_TIMEOUT           = 15.0     # seconds to scan for device
BLOCK_NOTIFY_TIMEOUT   = 10.0     # seconds to wait for each block request
FINAL_BLOCK_TIMEOUT    = 45.0     # allow extra time for final device-side image validation
INACTIVITY_TIMEOUT     = 10.0     # device-side inactivity timeout

# ==============================================================================
# Colors
# ==============================================================================
COLORS = {
    'bg_dark': '#1a1a2e', 'bg_card': '#16213e', 'bg_input': '#0f3460',
    'accent': '#e94560', 'accent2': '#0f9b0f', 'accent3': '#00d9ff',
    'text': '#ffffff', 'text_dim': '#8892b0', 'border': '#233554',
    'progress': '#00ff88', 'warning': '#ffaa00'
}

# ==============================================================================
# Version Comparison Utility
# ==============================================================================

def compare_versions(new_major, new_minor, new_rev, cur_major, cur_minor, cur_rev):
    """
    Compare two firmware versions (semantic versioning).

    Returns:
        1  if new > current  (upgrade OK)
        0  if new == current (same version, reject)
       -1  if new < current  (downgrade, reject)
    """
    new_packed = (new_major << 24) | (new_minor << 16) | new_rev
    cur_packed = (cur_major << 24) | (cur_minor << 16) | cur_rev

    if new_packed > cur_packed:
        return 1
    elif new_packed < cur_packed:
        return -1
    return 0


def version_string(major, minor, rev):
    """Format version as string."""
    return f"{major}.{minor}.{rev}"

# ==============================================================================
# MCUBoot Image Header Parser
# ==============================================================================

def parse_image_header(data: bytes) -> dict:
    """Parse the first 32 bytes of a MCUBoot signed image."""
    if len(data) < OAD_IMG_HDR_SIZE:
        return None

    magic, load_addr, hdr_size, protect_tlv_size, img_size, flags = \
        struct.unpack_from('<IIHHII', data, 0)
    # Offset 20: image_version (8 bytes)
    ver_major, ver_minor, ver_revision, ver_build = \
        struct.unpack_from('<BBHI', data, 20)
    # Offset 28: pad (4 bytes)

    return {
        'magic': magic,
        'magic_ok': (magic == IMAGE_MAGIC),
        'load_addr': load_addr,
        'hdr_size': hdr_size,
        'protect_tlv_size': protect_tlv_size,
        'img_size': img_size,
        'flags': flags,
        'version': f"{ver_major}.{ver_minor}.{ver_revision}+{ver_build}",
        'ver_major': ver_major,
        'ver_minor': ver_minor,
        'ver_revision': ver_revision,
        'ver_build': ver_build,
        'total_size': hdr_size + img_size,  # header + payload
    }


def check_image_signed(data: bytes) -> bool:
    """Check if a MCUBoot image has a TLV area with ECDSA signature."""
    hdr = parse_image_header(data)
    if not hdr or not hdr['magic_ok']:
        return False
    tlv_offset = hdr['hdr_size'] + hdr['protect_tlv_size'] + hdr['img_size']
    if tlv_offset + 4 > len(data):
        return False
    magic = struct.unpack_from('<H', data, tlv_offset)[0]
    if magic != IMAGE_TLV_INFO_MAGIC_VAL:
        return False
    # Scan TLV entries for ECDSA signature
    tlv_tot = struct.unpack_from('<H', data, tlv_offset + 2)[0]
    pos = 4  # skip info header
    while pos + 4 <= tlv_tot:
        tlv_type = struct.unpack_from('<H', data, tlv_offset + pos)[0]
        tlv_len = struct.unpack_from('<H', data, tlv_offset + pos + 2)[0]
        if tlv_type == IMAGE_TLV_ECDSA256_TYPE:
            return True
        pos += 4 + tlv_len
    return False


def sign_firmware_data(fw_data: bytes, key_path: str) -> bytes:
    """
    Sign a MCUBoot firmware image with ECDSA-P256.
    Returns the signed image data with TLV appended.
    """
    if not HAS_CRYPTO:
        raise RuntimeError("cryptography library not installed")

    hdr = parse_image_header(fw_data)
    if not hdr or not hdr['magic_ok']:
        raise ValueError("Invalid MCUBoot image")

    # Signed region: header + protected_tlv + payload
    signed_len = hdr['hdr_size'] + hdr['protect_tlv_size'] + hdr['img_size']
    signed_data = fw_data[:signed_len]

    # Load private key
    with open(key_path, 'rb') as f:
        private_key = serialization.load_pem_private_key(f.read(), password=None)

    if not isinstance(private_key, ec.EllipticCurvePrivateKey):
        raise ValueError("Key is not an EC private key")
    if private_key.curve.name != 'secp256r1':
        raise ValueError(f"Key curve is {private_key.curve.name}, expected secp256r1")

    # Compute SHA-256 of signed region
    digest = hashlib.sha256(signed_data).digest()

    # Compute KEYHASH: SHA-256 of the public key in DER (SubjectPublicKeyInfo) format
    # MCUBoot uses this to look up which key slot to verify with
    pub_key = private_key.public_key()
    pub_der = pub_key.public_bytes(
        serialization.Encoding.DER,
        serialization.PublicFormat.SubjectPublicKeyInfo
    )
    keyhash = hashlib.sha256(pub_der).digest()

    # Sign — MCUBoot expects the signature in ASN.1 DER format:
    #   SEQUENCE { INTEGER r, INTEGER s }
    # This is what private_key.sign() returns directly (DER-encoded).
    # Do NOT decode to raw r||s — MCUBoot's bootutil_decode_sig() parses ASN.1.
    der_sig = private_key.sign(signed_data, ec.ECDSA(hashes.SHA256()))

    # Build TLV area (must match imgtool order: SHA256 → KEYHASH → ECDSA256)
    sha_tlv  = struct.pack('<HH', IMAGE_TLV_SHA256_TYPE, 32) + digest
    key_tlv  = struct.pack('<HH', IMAGE_TLV_KEYHASH_TYPE, 32) + keyhash
    sig_tlv  = struct.pack('<HH', IMAGE_TLV_ECDSA256_TYPE, len(der_sig)) + der_sig
    tlv_entries = sha_tlv + key_tlv + sig_tlv
    tlv_total = 4 + len(tlv_entries)
    tlv_info = struct.pack('<HH', IMAGE_TLV_INFO_MAGIC_VAL, tlv_total)
    tlv_area = tlv_info + tlv_entries

    return signed_data + tlv_area


def reversion_image(fw_data: bytes, new_major: int, new_minor: int, new_rev: int,
                    key_path: str) -> bytes:
    """
    Re-sign a MCUBoot image with a new version number — no CCS rebuild required.

    Workflow:
      1. Strip the existing unprotected TLV trailer (old SHA256 + ECDSA sig).
      2. Patch the three version fields in the MCUBoot header at offsets 20-23.
      3. Re-sign the patched body, appending a fresh SHA256 + ECDSA TLV.

    MCUBoot image_header version layout (offset 20, 8 bytes total):
        uint8  ih_ver.major
        uint8  ih_ver.minor
        uint16 ih_ver.revision  (little-endian)
        uint32 ih_ver.build_num (left unchanged)

    Args:
        fw_data:   Original signed firmware bytes (imgtool output).
        new_major: Target major version (uint8).
        new_minor: Target minor version (uint8).
        new_rev:   Target revision (uint16).
        key_path:  Path to ECDSA P-256 private key PEM file.

    Returns:
        New signed firmware bytes with the patched version.
    """
    if not HAS_CRYPTO:
        raise RuntimeError("cryptography library not installed; run: pip install cryptography")

    hdr = parse_image_header(fw_data)
    if not hdr or not hdr['magic_ok']:
        raise ValueError(
            f"Invalid MCUBoot image (magic=0x{hdr['magic']:08X})" if hdr else "Invalid MCUBoot image"
        )

    # Signed body = MCUBoot header + protected TLV (usually 0) + image payload.
    # Everything beyond signed_len is the unprotected TLV (SHA256 + ECDSA) — discard it.
    signed_len = hdr['hdr_size'] + hdr['protect_tlv_size'] + hdr['img_size']
    body = bytearray(fw_data[:signed_len])

    # Patch version bytes at offset 20
    struct.pack_into('B',  body, 20, new_major)
    struct.pack_into('B',  body, 21, new_minor)
    struct.pack_into('<H', body, 22, new_rev)
    # build_num at offset 24 is left unchanged (typically 0)

    # Re-sign: appends fresh SHA256 + ECDSA TLV
    return sign_firmware_data(bytes(body), key_path)


# ==============================================================================
# OAD Backend (async BLE logic)
# ==============================================================================

class OADBackend:
    def __init__(self, log_queue, status_queue, progress_queue):
        self.loop = asyncio.new_event_loop()
        self.log_q = log_queue
        self.status_q = status_queue
        self.progress_q = progress_queue
        self.cmd_queue = Queue()
        self.running = False
        self._block_event = asyncio.Event()
        self._block_req_queue = asyncio.Queue()
        self._block_num_requested = -1
        self._identify_event = asyncio.Event()
        self._identify_status = -1
        self._ext_ctrl_event = asyncio.Event()
        self._ext_ctrl_data = b''
        self._dl_complete = False
        # Key rotation
        self._keyrot_event  = asyncio.Event()
        self._keyrot_status = -1

    def start_thread(self):
        self.thread = threading.Thread(target=self._run_loop, daemon=True)
        self.thread.start()

    def _run_loop(self):
        asyncio.set_event_loop(self.loop)
        self.loop.run_until_complete(self._main_task())

    async def _main_task(self):
        self.running = True
        while self.running:
            try:
                cmd = self.cmd_queue.get_nowait()
                await self._handle_command(cmd)
            except Empty:
                await asyncio.sleep(0.1)
            except Exception as e:
                self._log(f"ERROR: {e}")
                self.status_q.put({'status': 'error', 'error': str(e)})

    async def _wait_for_block_request(self, timeout: float):
        """Wait for the next OAD block request notification."""
        prev_status, blk_num = await asyncio.wait_for(self._block_req_queue.get(),
                                                      timeout=timeout)
        self._block_num_requested = blk_num
        return prev_status, blk_num

    def _drain_block_request_queue(self):
        """Drop stale block requests before starting a fresh transfer."""
        while True:
            try:
                self._block_req_queue.get_nowait()
            except asyncio.QueueEmpty:
                break

    async def _handle_command(self, cmd):
        action = cmd.get('action')
        if action == 'START_OAD':
            await self._full_oad_flow(cmd['address'], cmd['firmware_path'])
        elif action == 'KEY_ROT':
            await self._key_rotation_flow(cmd['address'], cmd['packet_path'])

    def send_command(self, cmd):
        self.cmd_queue.put(cmd)

    def _log(self, msg):
        self.log_q.put(msg)

    # ---- Notification Handlers ----

    def _on_identify_notify(self, sender: BleakGATTCharacteristic, data: bytearray):
        """Image Identify notification: 1 byte status."""
        self._identify_status = data[0] if len(data) > 0 else -1
        self.loop.call_soon_threadsafe(self._identify_event.set)
        self._log(f"  Image Identify response: status=0x{data[0]:02X}")

    def _on_ext_ctrl_notify(self, sender: BleakGATTCharacteristic, data: bytearray):
        """Extended Control notification: block requests or command responses."""
        self._ext_ctrl_data = bytes(data)

        if len(data) >= 6 and data[0] == EXT_CTRL_BLK_RSP_NOTIF:
            prev_status = data[1]
            blk_num = struct.unpack_from('<I', data, 2)[0]
            self._block_num_requested = blk_num

            if prev_status == OAD_DL_COMPLETE:
                self._dl_complete = True
                self._log(f"  Download COMPLETE signal received (next={blk_num})")
            self.loop.call_soon_threadsafe(self._block_req_queue.put_nowait,
                                           (prev_status, blk_num))
            self.loop.call_soon_threadsafe(self._block_event.set)
        else:
            self.loop.call_soon_threadsafe(self._ext_ctrl_event.set)

    # ---- Full OAD Flow ----

    async def _full_oad_flow(self, address: str, firmware_path: str):
        """Execute the direct A/B OAD flow against the running BMS app."""

        # Validate firmware file
        self._log("=" * 50)
        self._log("TI CC2340 OAD Firmware Updater")
        self._log("=" * 50)

        if not os.path.exists(firmware_path):
            self._log(f"ERROR: File not found: {firmware_path}")
            self.status_q.put({'status': 'error', 'error': 'File not found'})
            return

        fw_data = open(firmware_path, 'rb').read()
        self._log(f"Firmware: {os.path.basename(firmware_path)}")
        self._log(f"File size: {len(fw_data)} bytes")

        hdr = parse_image_header(fw_data)
        if not hdr or not hdr['magic_ok']:
            self._log(f"ERROR: Invalid MCUBoot image (magic: 0x{hdr['magic']:08X} != 0x{IMAGE_MAGIC:08X})")
            self.status_q.put({'status': 'error', 'error': 'Invalid MCUBoot image'})
            return

        self._log(f"Image version: {hdr['version']}")
        self._log(f"Image size: {hdr['img_size']} bytes (header: {hdr['hdr_size']})")
        self._log(f"Magic: OK (0x{hdr['magic']:08X})")
        self._log("")

        self.status_q.put({'status': 'phase1'})
        self._log("Connecting to running BMS app for direct OAD...")
        self._log("-" * 50)

        # Scan for device
        self._log(f"Scanning for {address}...")
        device = await self._find_device(address, timeout=SCAN_TIMEOUT)

        if not device:
            self._log("ERROR: Device not found!")
            self.status_q.put({'status': 'error', 'error': 'Device not found'})
            return

        self._log(f"Found: {device.address} ({device.name or 'Unknown'})")

        # Connect — mtu_size=256 is NOT used here because bleak 3.x on Windows
        # does not reliably negotiate MTU via the constructor, causing large
        # write-without-response packets to fail with WinError -2147024809.
        # MTU negotiation is handled explicitly after connect (see _phase2_oad).
        client = BleakClient(device)
        try:
            await client.connect()
            self._log("Connected to running application")
        except Exception as e:
            self._log(f"ERROR: Connection failed: {e}")
            self.status_q.put({'status': 'error', 'error': str(e)})
            return

        # The A/B architecture requires the full OAD service directly on the
        # running BMS app. The reset-only service indicates older firmware.
        reset_svc = None
        oad_svc = None
        for svc in client.services:
            if svc.uuid.lower() == OAD_RESET_SERVICE_UUID:
                reset_svc = svc
            if svc.uuid.lower() == OAD_SERVICE_UUID:
                oad_svc = svc

        if not oad_svc:
            if reset_svc:
                self._log("ERROR: Device is still running legacy reset-only OAD firmware.")
                self._log("Flash the new A/B application build first, then retry OTA.")
            else:
                self._log("ERROR: Full OAD Service (FFC0) not found on device!")
                self._log("Available services:")
                for svc in client.services:
                    self._log(f"  {svc.uuid}")
            await client.disconnect()
            self.status_q.put({'status': 'error', 'error': 'OAD Service not found'})
            return

        if reset_svc:
            self._log("Legacy reset service also present, but full OAD service is available.")

        self._log("OAD Service (FFC0) found on running application")
        await self._phase2_oad(client, fw_data, hdr)

    async def _phase2_oad(self, client: BleakClient, fw_data: bytes, hdr: dict):
        """Perform the actual OAD block transfer on the connected device."""

        # Verify OAD service is present
        oad_found = False
        for svc in client.services:
            if svc.uuid.lower() == OAD_SERVICE_UUID:
                oad_found = True
                break

        if not oad_found:
            self._log("ERROR: Full OAD Service (FFC0) not found on device!")
            self._log("Available services:")
            for svc in client.services:
                self._log(f"  {svc.uuid}")
            await client.disconnect()
            self.status_q.put({'status': 'error', 'error': 'OAD Service not found'})
            return

        self._log("OAD Service (FFC0) found!")

        # Determine write mode for OAD_IMG_BLOCK_UUID (FFC2).
        #
        # On Windows with bleak 3.x, write_gatt_char(..., response=False) uses ATT
        # Write Command (WriteWithoutResponse). Windows rejects it with
        # WinError -2147024809 (E_INVALIDARG) when the OS-level GattSession.MaxPduSize
        # is smaller than the packet — which happens when MTU negotiation did not
        # complete before the write (common on Windows 11 / bleak 3.x).
        #
        # write_gatt_char(..., response=True) uses ATT Write Request, which Windows
        # handles with its own fragmentation and does not hit the same size limit.
        # It is slightly slower (needs an ATT ack per block) but completely reliable.
        #
        # We check the characteristic's properties: if it advertises
        # "write-without-response" AND the negotiated MTU is large enough, use the
        # faster no-response path; otherwise fall back to response=True.
        block_char = client.services.get_characteristic(OAD_IMG_BLOCK_UUID)
        if block_char is None:
            self._log("ERROR: OAD Block characteristic (FFC2) not found!")
            await client.disconnect()
            self.status_q.put({'status': 'error', 'error': 'FFC2 characteristic not found'})
            return

        char_props = block_char.properties if hasattr(block_char, 'properties') else []
        self._log(f"FFC2 properties: {list(char_props)}")

        try:
            negotiated_mtu = client.mtu_size
        except Exception:
            negotiated_mtu = 23  # assume worst case
        self._log(f"Negotiated MTU: {negotiated_mtu} bytes")

        use_response = True

        # Step 1: Enable notifications on Image Identify (FFC1) and Ext Ctrl (FFC5)
        self._log("Enabling notifications on FFC1 (Image Identify)...")
        await client.start_notify(OAD_IMG_IDENTIFY_UUID, self._on_identify_notify)

        self._log("Enabling notifications on FFC5 (Extended Control)...")
        await client.start_notify(OAD_EXT_CTRL_UUID, self._on_ext_ctrl_notify)

        await asyncio.sleep(0.3)

        # Step 2: (Optional) Query block size
        self._log("Querying block size...")
        self._ext_ctrl_event.clear()
        await client.write_gatt_char(OAD_EXT_CTRL_UUID, bytes([EXT_CTRL_GET_BLK_SZ]))
        try:
            await asyncio.wait_for(self._ext_ctrl_event.wait(), timeout=5.0)
            if len(self._ext_ctrl_data) >= 3 and self._ext_ctrl_data[0] == EXT_CTRL_GET_BLK_SZ:
                blk_sz = struct.unpack_from('<H', self._ext_ctrl_data, 1)[0]
                self._log(f"  Block size: {blk_sz} bytes (payload: {blk_sz - 4})")
            else:
                self._log(f"  Block size query response: {self._ext_ctrl_data.hex()}")
        except asyncio.TimeoutError:
            self._log("  Block size query timed out, using default 240")

        mtu_payload = max(0, negotiated_mtu - 3)
        can_use_no_response = (
            "write-without-response" in char_props and
            blk_sz <= mtu_payload
        )
        use_response = not can_use_no_response
        if use_response:
            self._log(
                "Block write mode: response=True "
                f"(MTU payload {mtu_payload} < block size {blk_sz})"
            )
        else:
            self._log(
                "Block write mode: response=False "
                f"(MTU payload {mtu_payload} >= block size {blk_sz})"
            )

        # Step 3: Send image header to Image Identify (FFC1)
        self._log("Sending MCUBoot image header to FFC1...")
        self.status_q.put({'status': 'phase2_identify'})

        img_header = bytearray(fw_data[:OAD_IMG_HDR_SIZE])
        struct.pack_into('<I', img_header, 28, len(fw_data))
        self._identify_event.clear()
        self._identify_status = -1
        await client.write_gatt_char(OAD_IMG_IDENTIFY_UUID, bytes(img_header))

        try:
            await asyncio.wait_for(self._identify_event.wait(), timeout=5.0)
        except asyncio.TimeoutError:
            self._log("ERROR: Image Identify notification timed out!")
            await client.disconnect()
            self.status_q.put({'status': 'error', 'error': 'Image Identify timeout'})
            return

        if self._identify_status != OAD_SUCCESS:
            self._log(f"ERROR: Image rejected! Status: 0x{self._identify_status:02X}")
            await client.disconnect()
            self.status_q.put({'status': 'error', 'error': f'Image rejected (0x{self._identify_status:02X})'})
            return

        self._log("Image header ACCEPTED!")

        # Step 4: Start OAD
        self._log("Sending Start OAD command (0x03)...")
        self.status_q.put({'status': 'phase2_transfer'})

        self._block_event.clear()
        self._drain_block_request_queue()
        self._dl_complete = False
        await client.write_gatt_char(OAD_EXT_CTRL_UUID, bytes([EXT_CTRL_START_OAD]))

        # Wait for first block request
        try:
            _, next_blk_num = await self._wait_for_block_request(BLOCK_NOTIFY_TIMEOUT)
            self._log(f"  First block requested: {next_blk_num}")
        except asyncio.TimeoutError:
            self._log("ERROR: No block request received after Start OAD!")
            await client.disconnect()
            self.status_q.put({'status': 'error', 'error': 'No block request after Start OAD'})
            return

        # Step 5: Block transfer loop
        # The device-side OAD profile calculates candidateImgLen from
        # SwUpdate_CheckImageHeader(). After the SDK fix, this returns:
        #   ih_hdr_size + ih_img_size + ih_protect_tlv_size + 512
        # This includes room for the full MCUBoot image (header + payload + TLV).
        # We MUST match this exactly — the last block size is validated by the device.
        total_bytes = len(fw_data)
        transfer_size = total_bytes
        total_blocks = (transfer_size + OAD_BLOCK_SIZE - 1) // OAD_BLOCK_SIZE
        last_block_size = transfer_size % OAD_BLOCK_SIZE
        if last_block_size == 0:
            last_block_size = OAD_BLOCK_SIZE
        self._log(f"Starting block transfer: {total_blocks} blocks")
        self._log(f"  Transfer: {transfer_size} bytes (full signed image), File: {total_bytes} bytes")
        self._log(f"  Last block (#{total_blocks-1}): {last_block_size} bytes payload")
        self._log("")

        start_time = time.time()
        blocks_sent = 0
        blk_num = next_blk_num
        last_sent_blk_num = -1

        while True:
            if blk_num < 0:
                self._log("ERROR: Invalid block number requested")
                break

            if blk_num >= total_blocks:
                if self._dl_complete:
                    break
                self._log(f"ERROR: Requested block {blk_num} beyond total {total_blocks}")
                await client.disconnect()
                self.status_q.put({'status': 'error', 'error': f'Invalid block request {blk_num}'})
                return

            # Detect completion: block 0 re-requested after all blocks sent
            if blocks_sent >= total_blocks and blk_num <= 0:
                self._log(f"  Completion detected: blk_num={blk_num}, blocks_sent={blocks_sent}/{total_blocks}")
                self._dl_complete = True
                break

            # Determine how many payload bytes this block should carry.
            # The LAST block is a partial block (lastBlockSize bytes).
            # All other blocks are full OAD_BLOCK_SIZE (236) bytes.
            is_last_block = (blk_num == total_blocks - 1)
            this_block_payload_size = last_block_size if is_last_block else OAD_BLOCK_SIZE

            # Build the payload data — from file if available, 0xFF padding otherwise
            offset = blk_num * OAD_BLOCK_SIZE
            if offset < total_bytes:
                end = min(offset + this_block_payload_size, total_bytes)
                chunk = fw_data[offset:end]
                # Pad with 0xFF if we need more bytes than the file has
                if len(chunk) < this_block_payload_size:
                    chunk = chunk + b'\xff' * (this_block_payload_size - len(chunk))
            else:
                # Entirely beyond file — all 0xFF padding
                chunk = b'\xff' * this_block_payload_size

            # Build block write: [4-byte block num LE] + [payload data]
            blk_payload = struct.pack('<I', blk_num) + chunk
            try:
                await client.write_gatt_char(OAD_IMG_BLOCK_UUID, blk_payload,
                                             response=use_response)
            except Exception as write_err:
                self._log(f"ERROR: Block write failed (blk={blk_num}): {write_err}")
                await client.disconnect()
                self.status_q.put({'status': 'error', 'error': f'Block write failed: {write_err}'})
                return

            last_sent_blk_num = blk_num
            blocks_sent += 1
            progress_pct = min(100.0, (blocks_sent / total_blocks) * 100.0)
            elapsed = time.time() - start_time
            speed = (blocks_sent * OAD_BLOCK_SIZE) / elapsed if elapsed > 0 else 0

            self.progress_q.put({
                'blocks_sent': blocks_sent,
                'total_blocks': total_blocks,
                'progress': progress_pct,
                'speed': speed,
                'elapsed': elapsed
            })

            # Log every 50 blocks
            if blocks_sent % 50 == 0 or blocks_sent == total_blocks:
                self._log(f"  Block {blocks_sent}/{total_blocks} ({progress_pct:.1f}%) "
                          f"[{speed/1024:.1f} KB/s]")

            # Wait for next block request
            notify_timeout = (FINAL_BLOCK_TIMEOUT
                              if last_sent_blk_num >= (total_blocks - 1)
                              else BLOCK_NOTIFY_TIMEOUT)
            try:
                prev_status, blk_num = await self._wait_for_block_request(notify_timeout)
                if prev_status == OAD_DL_COMPLETE:
                    self._dl_complete = True
                    break
            except asyncio.TimeoutError:
                if last_sent_blk_num >= (total_blocks - 1):
                    self._log(f"  Final block {last_sent_blk_num} sent; device may still be validating image. Proceeding.")
                    self._dl_complete = True
                    break
                # If all blocks were already sent, treat timeout as completion
                if blocks_sent >= total_blocks:
                    self._log(f"  No final completion notification after sending all {blocks_sent} blocks; proceeding")
                    self._dl_complete = True
                    break
                self._log(f"ERROR: Block request timeout after sending block {last_sent_blk_num} "
                          f"(requested next: {blk_num}, sent: {blocks_sent}/{total_blocks})")
                await client.disconnect()
                self.status_q.put({'status': 'error',
                                   'error': f'Block timeout after sending {last_sent_blk_num}'})
                return

        # Step 6: Download complete - enable image
        elapsed = time.time() - start_time
        self._log("")
        self._log(f"Transfer complete! {blocks_sent} blocks in {elapsed:.1f}s "
                  f"({(blocks_sent * OAD_BLOCK_SIZE / 1024):.1f} KB)")
        self._log("Sending Enable Image command (0x04)...")
        self.status_q.put({'status': 'phase2_enable'})

        self._ext_ctrl_event.clear()
        await client.write_gatt_char(OAD_EXT_CTRL_UUID, bytes([EXT_CTRL_ENABLE_IMG]))

        try:
            await asyncio.wait_for(self._ext_ctrl_event.wait(), timeout=5.0)
            if len(self._ext_ctrl_data) >= 2:
                self._log(f"  Enable response: cmd=0x{self._ext_ctrl_data[0]:02X} "
                          f"status=0x{self._ext_ctrl_data[1]:02X}")
        except asyncio.TimeoutError:
            self._log("  Enable response timed out (device may have already reset)")

        # Device will disconnect and reboot
        self._log("")
        self._log("Device is rebooting with new firmware...")
        self._log("=" * 50)
        self._log("OAD UPDATE COMPLETE!")
        self._log("Check the version after the restart. If it is still the old one, the board refused the")
        self._log("image: it was not signed with the key the board uses.")
        self._log("=" * 50)

        await asyncio.sleep(1.0)
        try:
            if client.is_connected:
                await client.disconnect()
        except Exception:
            pass

        self.status_q.put({'status': 'complete'})

    # ---- Key Rotation Flow ----

    def _on_keyrot_notify(self, sender: BleakGATTCharacteristic, data: bytearray):
        """FFB2 status notification: 1-byte KeyRotationResult_e."""
        self._keyrot_status = data[0] if data else -1
        self.loop.call_soon_threadsafe(self._keyrot_event.set)

    async def _key_rotation_flow(self, address: str, packet_path: str):
        self._log("=" * 50)
        self._log("Key Rotation")
        self._log("=" * 50)

        # --- Load and validate raw packet ---
        if not os.path.exists(packet_path):
            self._log(f"ERROR: File not found: {packet_path}")
            self.status_q.put({'status': 'keyrot_error', 'error': 'File not found'})
            return

        raw = open(packet_path, 'rb').read()
        self._log(f"Packet file : {os.path.basename(packet_path)}")
        self._log(f"Raw size    : {len(raw)} bytes")

        # Accept either AWS raw packet OR prep_keyrot_ble.py output (2-byte LE len + payload)
        if len(raw) >= 2:
            inner_len = struct.unpack("<H", raw[:2])[0]
            if inner_len == len(raw) - 2 and inner_len >= KEY_ROT_MIN_PACKET:
                self._log("NOTE: Stripping leading 2-byte BLE length (prep_keyrot_ble / pre-wrapped file).")
                raw = raw[2:]

        if len(raw) < 76:
            self._log("ERROR: Packet too small (< 76 bytes). Not a valid rotation packet.")
            self.status_q.put({'status': 'keyrot_error', 'error': 'Packet too small'})
            return

        # Parse and display packet info
        key_version = struct.unpack(">I", raw[:4])[0]
        new_key_x   = raw[4:36].hex()
        new_key_y   = raw[36:68].hex()
        der_sig     = raw[68:]
        self._log(f"keyVersion  : {key_version} (anti-rollback counter)")
        self._log(f"newPubKey X : {new_key_x[:32]}...")
        self._log(f"newPubKey Y : {new_key_y[:32]}...")
        self._log(f"DER sig len : {len(der_sig)} bytes")

        # Optionally verify L1 root signature locally (same key as root_public_key.h)
        if HAS_CRYPTO:
            root_key_path = resolve_key_rotation_root_pem()
            if root_key_path:
                try:
                    pub = serialization.load_pem_public_key(
                        open(root_key_path, "rb").read()
                    )
                    pub.verify(der_sig, raw[:68], ec.ECDSA(hashes.SHA256()))
                    self._log(f"Local sig verify : PASS (L1 root {os.path.basename(root_key_path)})")
                except Exception as ve:
                    self._log(f"Local sig verify : FAIL — {ve}")
                    self._log("WARNING: Device will reject if firmware uses a different L1 root.")
            else:
                self._log(
                    "(skipping local verify — add tools/root_public_key.pem or "
                    "tools/root_l1_public_TEST.pem, or set KEY_ROT_ROOT_PUBLIC_PEM)"
                )

        # Prepend 2-byte LE length prefix required by the BLE service transport
        ble_packet = struct.pack('<H', len(raw)) + raw
        self._log(f"BLE packet  : {len(ble_packet)} bytes (with 2-byte length prefix)")
        self._log("")

        # --- Connect ---
        self.status_q.put({'status': 'keyrot_connecting'})
        self._log(f"Scanning for {address}...")
        device = await self._find_device(address, timeout=SCAN_TIMEOUT)
        if not device:
            self._log("ERROR: Device not found!")
            self.status_q.put({'status': 'keyrot_error', 'error': 'Device not found'})
            return

        self._log(f"Found: {device.address} ({device.name or 'Unknown'})")
        client = BleakClient(device)
        try:
            await client.connect()
            self._log("Connected")
        except Exception as e:
            self._log(f"ERROR: Connection failed: {e}")
            self.status_q.put({'status': 'keyrot_error', 'error': str(e)})
            return

        # --- Check service exists ---
        keyrot_svc = None
        for svc in client.services:
            if svc.uuid.lower() == KEY_ROT_SERVICE_UUID:
                keyrot_svc = svc
                break

        if not keyrot_svc:
            self._log("ERROR: Key Rotation Service (FFB0) not found on device!")
            self._log("Available services:")
            for svc in client.services:
                self._log(f"  {svc.uuid}")
            await client.disconnect()
            self.status_q.put({'status': 'keyrot_error', 'error': 'Key Rotation Service not found'})
            return

        self._log("Key Rotation Service (FFB0) found")

        # --- Enable notify on FFB2, write packet to FFB1 ---
        self.status_q.put({'status': 'keyrot_sending'})
        self._keyrot_event.clear()
        self._keyrot_status = -1

        await client.start_notify(KEY_ROT_STATUS_UUID, self._on_keyrot_notify)
        self._log("Notify enabled on FFB2 (status)")
        await asyncio.sleep(0.2)

        # Write full BLE packet to FFB1; bleak uses Long Write if > MTU-3
        self._log(f"Writing {len(ble_packet)} bytes to FFB1 (data)...")
        try:
            await client.write_gatt_char(KEY_ROT_DATA_UUID, ble_packet, response=True)
        except Exception as we:
            self._log(f"ERROR: Write to FFB1 failed: {we}")
            await client.disconnect()
            self.status_q.put({'status': 'keyrot_error', 'error': f'Write failed: {we}'})
            return

        # --- Wait for status notification on FFB2 ---
        self._log("Waiting for status notification on FFB2...")
        try:
            await asyncio.wait_for(self._keyrot_event.wait(), timeout=10.0)
        except asyncio.TimeoutError:
            self._log("ERROR: No status notification received (timeout 10 s)")
            await client.disconnect()
            self.status_q.put({'status': 'keyrot_error', 'error': 'Status timeout'})
            return

        code = self._keyrot_status
        name, desc = KEY_ROT_RESULTS.get(code, ("?", f"Unknown code 0x{code:02X}"))
        self._log("")
        if code == 0x00:
            self._log(f"RESULT: {name} — {desc}")
            self._log("Now upload an image signed with the NEW key. Do not restart the board before that:")
            self._log("the key is stored only when such an image has arrived.")
        else:
            self._log(f"RESULT: ERROR {name} (0x{code:02X}) — {desc}")

        await asyncio.sleep(0.5)
        try:
            if client.is_connected:
                await client.disconnect()
        except Exception:
            pass

        self._log("=" * 50)
        if code == 0x00:
            self.status_q.put({'status': 'keyrot_ok', 'key_version': key_version})
        else:
            self.status_q.put({'status': 'keyrot_error',
                               'error': f'{name}: {desc}', 'code': code})

    # ---- Helper: Find device by MAC ----

    async def _find_device(self, target_address: str, timeout: float = 10.0):
        """Scan for a BLE device by MAC address."""
        devices = await BleakScanner.discover(timeout=timeout)
        for d in devices:
            addr_norm = d.address.upper().replace("-", ":")
            target_norm = target_address.upper().replace("-", ":")
            if addr_norm == target_norm:
                return d
        # Also try a friendly-name match to help when the OS reports the board
        # under a cached name instead of the requested MAC.
        for d in devices:
            name_upper = (d.name or "").upper()
            if d.name and ("OAD" in name_upper or "BMS" in name_upper or "VOUWL" in name_upper):
                self._log(f"  Found device by name: {d.address} ({d.name})")
                return d
        return None

# ==============================================================================
# GUI APPLICATION
# ==============================================================================

class OADUpdaterApp:
    def __init__(self, root):
        self.root = root
        self.root.title("CC2340 OAD Firmware Updater")
        self.root.geometry("800x700")
        self.root.configure(bg=COLORS['bg_dark'])
        self.root.resizable(True, True)

        self.log_queue = Queue()
        self.status_queue = Queue()
        self.progress_queue = Queue()

        self.firmware_path  = None
        self.keyrot_path    = None

        self.backend = OADBackend(self.log_queue, self.status_queue, self.progress_queue)
        self.backend.start_thread()

        self._build_ui()
        self._gui_loop()

    def _build_ui(self):
        main = tk.Frame(self.root, bg=COLORS['bg_dark'])
        main.pack(fill=tk.BOTH, expand=True, padx=15, pady=15)

        # Title
        tk.Label(main, text="⚡ CC2340 OAD Firmware Updater",
                 bg=COLORS['bg_dark'], fg=COLORS['accent'],
                 font=('Segoe UI', 16, 'bold')).pack(anchor='w', pady=(0, 10))

        # === Device Settings Card ===
        card1 = tk.Frame(main, bg=COLORS['bg_card'], highlightthickness=1,
                         highlightbackground=COLORS['border'])
        card1.pack(fill=tk.X, pady=5)

        tk.Label(card1, text="📡 Device", bg=COLORS['bg_card'], fg=COLORS['accent'],
                 font=('Segoe UI', 11, 'bold')).pack(anchor='w', padx=15, pady=(10, 5))

        row1 = tk.Frame(card1, bg=COLORS['bg_card'])
        row1.pack(fill=tk.X, padx=15, pady=5)

        tk.Label(row1, text="MAC Address:", bg=COLORS['bg_card'], fg=COLORS['text_dim'],
                 font=('Segoe UI', 10)).pack(side=tk.LEFT)
        self.ent_mac = tk.Entry(row1, width=22, bg=COLORS['bg_input'], fg=COLORS['text'],
                                insertbackground=COLORS['text'], font=('Consolas', 11))
        self.ent_mac.insert(0, "48:A3:BD:C6:48:F9")
        self.ent_mac.pack(side=tk.LEFT, padx=10)

        self.lbl_status = tk.Label(row1, text="● Ready", bg=COLORS['bg_card'],
                                   fg=COLORS['accent3'], font=('Segoe UI', 10, 'bold'))
        self.lbl_status.pack(side=tk.RIGHT, padx=10)

        # === Firmware File Card ===
        card2 = tk.Frame(main, bg=COLORS['bg_card'], highlightthickness=1,
                         highlightbackground=COLORS['border'])
        card2.pack(fill=tk.X, pady=5)

        tk.Label(card2, text="📦 Firmware Image", bg=COLORS['bg_card'], fg=COLORS['accent'],
                 font=('Segoe UI', 11, 'bold')).pack(anchor='w', padx=15, pady=(10, 5))

        row2 = tk.Frame(card2, bg=COLORS['bg_card'])
        row2.pack(fill=tk.X, padx=15, pady=5)

        self.lbl_file = tk.Label(row2, text="No file selected", bg=COLORS['bg_dark'],
                                 fg=COLORS['text_dim'], font=('Consolas', 9),
                                 anchor='w', padx=8, pady=4)
        self.lbl_file.pack(side=tk.LEFT, fill=tk.X, expand=True)

        tk.Button(row2, text="📂 Browse", bg=COLORS['accent3'], fg='black',
                  font=('Segoe UI', 10, 'bold'), command=self._browse_file,
                  relief=tk.FLAT).pack(side=tk.RIGHT, padx=(10, 0))

        # Image info
        self.lbl_img_info = tk.Label(card2, text="", bg=COLORS['bg_card'],
                                     fg=COLORS['text_dim'], font=('Consolas', 9),
                                     anchor='w', justify=tk.LEFT)
        self.lbl_img_info.pack(fill=tk.X, padx=15, pady=(0, 5))

        # OAD version override row — auto-filled on file browse, editable by user
        ver_row = tk.Frame(card2, bg=COLORS['bg_card'])
        ver_row.pack(fill=tk.X, padx=15, pady=(0, 10))

        tk.Label(ver_row, text="OAD Version:", bg=COLORS['bg_card'], fg=COLORS['text_dim'],
                 font=('Segoe UI', 10)).pack(side=tk.LEFT)

        self.ent_ver_major = tk.Entry(ver_row, width=4, bg=COLORS['bg_input'],
                                      fg=COLORS['text'], insertbackground=COLORS['text'],
                                      font=('Consolas', 11), justify='center')
        self.ent_ver_major.insert(0, "1")
        self.ent_ver_major.pack(side=tk.LEFT, padx=(8, 2))

        tk.Label(ver_row, text=".", bg=COLORS['bg_card'], fg=COLORS['text_dim'],
                 font=('Consolas', 11, 'bold')).pack(side=tk.LEFT)

        self.ent_ver_minor = tk.Entry(ver_row, width=4, bg=COLORS['bg_input'],
                                      fg=COLORS['text'], insertbackground=COLORS['text'],
                                      font=('Consolas', 11), justify='center')
        self.ent_ver_minor.insert(0, "0")
        self.ent_ver_minor.pack(side=tk.LEFT, padx=2)

        tk.Label(ver_row, text=".", bg=COLORS['bg_card'], fg=COLORS['text_dim'],
                 font=('Consolas', 11, 'bold')).pack(side=tk.LEFT)

        self.ent_ver_rev = tk.Entry(ver_row, width=5, bg=COLORS['bg_input'],
                                    fg=COLORS['text'], insertbackground=COLORS['text'],
                                    font=('Consolas', 11), justify='center')
        self.ent_ver_rev.insert(0, "1")
        self.ent_ver_rev.pack(side=tk.LEFT, padx=(2, 8))

        tk.Button(ver_row, text="+1", bg=COLORS['bg_input'], fg=COLORS['accent3'],
                  font=('Segoe UI', 9, 'bold'), command=self._auto_increment_ver,
                  relief=tk.FLAT, padx=6).pack(side=tk.LEFT, padx=2)

        tk.Label(ver_row, text="← auto-filled from image; edit to override",
                 bg=COLORS['bg_card'], fg=COLORS['text_dim'],
                 font=('Segoe UI', 8)).pack(side=tk.LEFT, padx=8)

        # === Key Rotation Card ===
        card_kr = tk.Frame(main, bg=COLORS['bg_card'], highlightthickness=1,
                           highlightbackground=COLORS['border'])
        card_kr.pack(fill=tk.X, pady=5)

        tk.Label(card_kr, text="🔑 Key Rotation", bg=COLORS['bg_card'], fg=COLORS['accent'],
                 font=('Segoe UI', 11, 'bold')).pack(anchor='w', padx=15, pady=(10, 5))

        row_kr = tk.Frame(card_kr, bg=COLORS['bg_card'])
        row_kr.pack(fill=tk.X, padx=15, pady=5)

        self.lbl_keyrot_file = tk.Label(row_kr, text="No packet file selected",
                                        bg=COLORS['bg_dark'], fg=COLORS['text_dim'],
                                        font=('Consolas', 9), anchor='w', padx=8, pady=4)
        self.lbl_keyrot_file.pack(side=tk.LEFT, fill=tk.X, expand=True)

        tk.Button(row_kr, text="📂 Browse", bg=COLORS['accent3'], fg='black',
                  font=('Segoe UI', 10, 'bold'), command=self._browse_keyrot,
                  relief=tk.FLAT).pack(side=tk.RIGHT, padx=(10, 0))

        self.lbl_keyrot_info = tk.Label(card_kr, text="", bg=COLORS['bg_card'],
                                        fg=COLORS['text_dim'], font=('Consolas', 9), anchor='w')
        self.lbl_keyrot_info.pack(fill=tk.X, padx=15, pady=(0, 5))

        self.lbl_keyrot_status = tk.Label(card_kr, text="",
                                          bg=COLORS['bg_card'], fg=COLORS['accent3'],
                                          font=('Segoe UI', 10, 'bold'))
        self.lbl_keyrot_status.pack(anchor='w', padx=15, pady=(0, 5))

        self.btn_keyrot = tk.Button(card_kr, text="🔄 Rotate Key",
                                    bg=COLORS['warning'], fg='black',
                                    font=('Segoe UI', 11, 'bold'),
                                    command=self._start_keyrot, relief=tk.FLAT,
                                    padx=20, pady=6)
        self.btn_keyrot.pack(padx=15, pady=(0, 10), anchor='w')

        # === Progress Card ===
        card3 = tk.Frame(main, bg=COLORS['bg_card'], highlightthickness=1,
                         highlightbackground=COLORS['border'])
        card3.pack(fill=tk.X, pady=5)

        tk.Label(card3, text="📊 Progress", bg=COLORS['bg_card'], fg=COLORS['accent'],
                 font=('Segoe UI', 11, 'bold')).pack(anchor='w', padx=15, pady=(10, 5))

        prog_frame = tk.Frame(card3, bg=COLORS['bg_card'])
        prog_frame.pack(fill=tk.X, padx=15, pady=5)

        # Progress bar (custom canvas)
        self.progress_canvas = tk.Canvas(prog_frame, bg=COLORS['bg_dark'],
                                         height=30, highlightthickness=0)
        self.progress_canvas.pack(fill=tk.X)
        self.progress_bar = self.progress_canvas.create_rectangle(0, 0, 0, 30,
                                                                   fill=COLORS['progress'], outline='')
        self.progress_text = self.progress_canvas.create_text(400, 15, text="0%",
                                                               fill=COLORS['text'],
                                                               font=('Consolas', 11, 'bold'))

        self.lbl_progress_detail = tk.Label(card3, text="Blocks: 0/0 | Speed: -- | Elapsed: --",
                                            bg=COLORS['bg_card'], fg=COLORS['text_dim'],
                                            font=('Consolas', 9))
        self.lbl_progress_detail.pack(padx=15, pady=(0, 10))

        # === Action Buttons ===
        btn_frame = tk.Frame(main, bg=COLORS['bg_dark'])
        btn_frame.pack(fill=tk.X, pady=10)

        self.btn_start = tk.Button(btn_frame, text="🚀 Start OAD Update",
                                   bg=COLORS['accent2'], fg='white',
                                   font=('Segoe UI', 12, 'bold'),
                                   command=self._start_oad, relief=tk.FLAT,
                                   padx=20, pady=8)
        self.btn_start.pack(side=tk.LEFT, fill=tk.X, expand=True, padx=(0, 5))

        self.btn_cancel = tk.Button(btn_frame, text="⛔ Cancel",
                                    bg=COLORS['accent'], fg='white',
                                    font=('Segoe UI', 12, 'bold'),
                                    state=tk.DISABLED, relief=tk.FLAT,
                                    padx=20, pady=8)
        self.btn_cancel.pack(side=tk.RIGHT, padx=(5, 0))

        # === Log Card ===
        card4 = tk.Frame(main, bg=COLORS['bg_card'], highlightthickness=1,
                         highlightbackground=COLORS['border'])
        card4.pack(fill=tk.BOTH, expand=True, pady=5)

        tk.Label(card4, text="📋 Log", bg=COLORS['bg_card'], fg=COLORS['accent'],
                 font=('Segoe UI', 11, 'bold')).pack(anchor='w', padx=15, pady=(10, 5))

        log_frame = tk.Frame(card4, bg=COLORS['bg_dark'])
        log_frame.pack(fill=tk.BOTH, expand=True, padx=15, pady=(0, 10))

        scrollbar = tk.Scrollbar(log_frame)
        scrollbar.pack(side=tk.RIGHT, fill=tk.Y)

        self.txt_log = tk.Text(log_frame, bg=COLORS['bg_dark'], fg=COLORS['text_dim'],
                               font=('Consolas', 9), wrap=tk.WORD, state=tk.DISABLED,
                               yscrollcommand=scrollbar.set, height=12)
        self.txt_log.pack(fill=tk.BOTH, expand=True)
        scrollbar.config(command=self.txt_log.yview)

    def _log(self, msg):
        self.txt_log.config(state=tk.NORMAL)
        ts = datetime.now().strftime('%H:%M:%S')
        self.txt_log.insert(tk.END, f"[{ts}] {msg}\n")
        self.txt_log.see(tk.END)
        self.txt_log.config(state=tk.DISABLED)

    def _browse_file(self):
        path = filedialog.askopenfilename(
            title="Select OAD Firmware Binary",
            filetypes=[("Binary files", "*.bin"), ("All files", "*.*")],
            initialdir=os.path.join(os.path.dirname(__file__), "Release")
        )
        if path:
            self.firmware_path = path
            self.lbl_file.config(text=os.path.basename(path), fg=COLORS['text'])

            # Parse and show header info
            with open(path, 'rb') as f:
                data = f.read()
            hdr = parse_image_header(data)
            if hdr and hdr['magic_ok']:
                # Check if image is already signed
                is_signed = check_image_signed(data)
                sig_status = "\u2714 Signed" if is_signed else "\u2718 Unsigned (will auto-sign)"
                info = (f"Magic: OK | Version: {hdr['version']} | "
                        f"Image size: {hdr['img_size']} bytes | "
                        f"Header: {hdr['hdr_size']} bytes | "
                        f"File: {os.path.getsize(path)} bytes | "
                        f"{sig_status}")
                self.lbl_img_info.config(text=info, fg=COLORS['accent2'])

                # Auto-fill from MCUBoot header so GUI matches the file — avoids
                # unintended re-version/re-sign. (Old behavior: revision+1 forced
                # re-sign every time; after key rotation that used factory key and
                # broke OAD.) Use "+1 Rev" only when you want a new patch + re-sign.
                self.ent_ver_major.delete(0, tk.END)
                self.ent_ver_major.insert(0, str(hdr['ver_major']))
                self.ent_ver_minor.delete(0, tk.END)
                self.ent_ver_minor.insert(0, str(hdr['ver_minor']))
                self.ent_ver_rev.delete(0, tk.END)
                self.ent_ver_rev.insert(0, str(hdr['ver_revision']))
            else:
                magic_hex = f"0x{hdr['magic']:08X}" if hdr else "N/A"
                self.lbl_img_info.config(
                    text=f"WARNING: Invalid MCUBoot magic ({magic_hex}). Expected 0x96F3B83D",
                    fg=COLORS['accent'])

    def _browse_keyrot(self):
        path = filedialog.askopenfilename(
            title="Select Key Rotation Packet (.bin)",
            filetypes=[("Binary files", "*.bin"), ("All files", "*.*")],
            initialdir=os.path.expanduser("~\\Downloads")
        )
        if not path:
            return
        self.keyrot_path = path
        raw = open(path, 'rb').read()
        self.lbl_keyrot_file.config(text=os.path.basename(path), fg=COLORS['text'])

        if len(raw) >= 68:
            key_version = struct.unpack(">I", raw[:4])[0]
            info = (f"keyVersion={key_version} | "
                    f"newPubKey X: {raw[4:12].hex()}... | "
                    f"DER sig: {len(raw)-68} bytes")
            self.lbl_keyrot_info.config(text=info, fg=COLORS['accent2'])
        else:
            self.lbl_keyrot_info.config(text="WARNING: File too small for a valid rotation packet",
                                        fg=COLORS['accent'])
        self.lbl_keyrot_status.config(text="")

    def _start_keyrot(self):
        addr = self.ent_mac.get().strip()
        if not addr:
            messagebox.showerror("Error", "Enter a MAC address!")
            return
        if not self.keyrot_path:
            messagebox.showerror("Error", "Select a key rotation packet file first!")
            return

        raw = open(self.keyrot_path, 'rb').read()
        key_version = struct.unpack(">I", raw[:4])[0] if len(raw) >= 4 else 0
        if not messagebox.askyesno(
                "Confirm Key Rotation",
                f"Send key rotation packet to {addr}?\n\n"
                f"File    : {os.path.basename(self.keyrot_path)}\n"
                f"Version : {key_version}\n\n"
                f"IMPORTANT: Device does NOT reboot after rotation.\n"
                f"Immediately follow with OAD using firmware signed with the new key.\n"
                f"The reboot happens only when OAD completes.\n\n"
                f"Future firmware updates MUST be signed with the new key."):
            return

        self.btn_keyrot.config(state=tk.DISABLED)
        self.lbl_keyrot_status.config(text="● Sending...", fg=COLORS['warning'])
        self.backend.send_command({
            'action':      'KEY_ROT',
            'address':     addr,
            'packet_path': self.keyrot_path,
        })

    def _auto_increment_ver(self):
        """Bump the revision field by 1."""
        try:
            rev = int(self.ent_ver_rev.get())
            self.ent_ver_rev.delete(0, tk.END)
            self.ent_ver_rev.insert(0, str(rev + 1))
        except ValueError:
            pass

    def _start_oad(self):
        addr = self.ent_mac.get().strip()
        if not addr:
            messagebox.showerror("Error", "Enter a MAC address!")
            return
        if not self.firmware_path:
            messagebox.showerror("Error", "Select a firmware file first!")
            return

        actual_fw_path = self.firmware_path
        with open(self.firmware_path, 'rb') as f:
            fw_data = f.read()

        # --- Version override / re-sign ---
        # Read the target version from the GUI fields.  If it differs from the
        # version baked into the image by imgtool (CCS post-build), we strip
        # the old TLV, patch the header bytes, and re-sign — no CCS rebuild needed.
        try:
            t_major = int(self.ent_ver_major.get())
            t_minor = int(self.ent_ver_minor.get())
            t_rev   = int(self.ent_ver_rev.get())
        except ValueError:
            messagebox.showerror("Error", "OAD Version fields must be integers (e.g. 1  0  2)")
            return

        src_hdr = parse_image_header(fw_data)
        image_already_signed = check_image_signed(fw_data)

        if src_hdr and src_hdr['magic_ok']:
            # Do NOT re-version based on GUI when the file is already imgtool-signed.
            # Stale or wrong GUI (e.g. revision bumped) used to re-sign with the default
            # factory key and broke OAD after key rotation.
            if image_already_signed:
                needs_reversion = False
            else:
                needs_reversion = (t_major != src_hdr['ver_major'] or
                                   t_minor != src_hdr['ver_minor'] or
                                   t_rev   != src_hdr['ver_revision'])
            if needs_reversion:
                oad_key = resolve_oad_signing_key()
                if not HAS_CRYPTO or not oad_key:
                    messagebox.showerror(
                        "Re-version Error",
                        "Need 'cryptography' package + a signing key to re-version.\n\n"
                        "Set OAD_SIGNING_KEY to fw_private_key.pem after key rotation.\n"
                        "Run: pip install cryptography")
                    return
                old_ver = (f"{src_hdr['ver_major']}.{src_hdr['ver_minor']}"
                           f".{src_hdr['ver_revision']}")
                new_ver = f"{t_major}.{t_minor}.{t_rev}"
                self._log(f"Re-versioning image: {old_ver} → {new_ver}")
                self._log(f"Re-sign key: {os.path.basename(oad_key)}")
                try:
                    fw_data = reversion_image(fw_data, t_major, t_minor, t_rev,
                                              oad_key)
                    base, ext = os.path.splitext(self.firmware_path)
                    actual_fw_path = f"{base}_v{t_major}.{t_minor}.{t_rev}_oad{ext}"
                    with open(actual_fw_path, 'wb') as f:
                        f.write(fw_data)
                    self._log(f"Re-versioned image saved: {os.path.basename(actual_fw_path)}")
                except Exception as e:
                    messagebox.showerror("Re-version Error", f"Failed to re-version image:\n{e}")
                    return

        # Auto-sign firmware if not already signed (re-check after optional re-version)
        if not check_image_signed(fw_data):
            oad_key = resolve_oad_signing_key()
            if HAS_CRYPTO and oad_key:
                self._log(f"Firmware not signed. Auto-signing with {os.path.basename(oad_key)}...")
                try:
                    signed_data = sign_firmware_data(fw_data, oad_key)
                    # Save signed copy
                    base, ext = os.path.splitext(self.firmware_path)
                    signed_path = f"{base}_signed{ext}"
                    with open(signed_path, 'wb') as f:
                        f.write(signed_data)
                    actual_fw_path = signed_path
                    self._log(f"Signed firmware saved: {os.path.basename(signed_path)}")
                except Exception as e:
                    messagebox.showerror("Signing Error", f"Failed to sign firmware: {e}")
                    return
            else:
                if not messagebox.askyesno("Unsigned Firmware",
                    "Firmware is NOT signed. The device may reject this update.\n\n"
                    "Continue anyway?"):
                    return
                self._log("WARNING: Sending unsigned firmware")

        # Confirm (use final fw_data / path actually sent)
        fname = os.path.basename(actual_fw_path)
        hdr_final = parse_image_header(fw_data)
        file_ver = (f"{hdr_final['ver_major']}.{hdr_final['ver_minor']}."
                    f"{hdr_final['ver_revision']}+{hdr_final.get('ver_build', '?')}"
                    if hdr_final and hdr_final['magic_ok'] else "?")
        oad_ver = f"{t_major}.{t_minor}.{t_rev}"
        ver_note = f"\nImage header: {file_ver}  (GUI M.m.r: {oad_ver})"
        if not messagebox.askyesno("Confirm OAD Update",
                                   f"Flash '{fname}' to device {addr}?{ver_note}\n\n"
                                   f"The device will reboot during this process.\n"
                                   f"Do NOT disconnect power during the update!"):
            return

        self.btn_start.config(state=tk.DISABLED)
        self.btn_cancel.config(state=tk.NORMAL)
        self._reset_progress()

        self.backend.send_command({
            'action': 'START_OAD',
            'address': addr,
            'firmware_path': actual_fw_path
        })

    def _reset_progress(self):
        self.progress_canvas.coords(self.progress_bar, 0, 0, 0, 30)
        self.progress_canvas.itemconfig(self.progress_text, text="0%")
        self.lbl_progress_detail.config(text="Blocks: 0/0 | Speed: -- | Elapsed: --")

    def _update_progress(self, info):
        w = self.progress_canvas.winfo_width()
        pct = info['progress']
        bar_w = int(w * pct / 100.0)
        self.progress_canvas.coords(self.progress_bar, 0, 0, bar_w, 30)
        self.progress_canvas.itemconfig(self.progress_text, text=f"{pct:.1f}%")

        elapsed = info['elapsed']
        speed_kb = info['speed'] / 1024.0
        eta = ((info['total_blocks'] - info['blocks_sent']) * OAD_BLOCK_SIZE / info['speed']
               if info['speed'] > 0 else 0)

        detail = (f"Blocks: {info['blocks_sent']}/{info['total_blocks']} | "
                  f"Speed: {speed_kb:.1f} KB/s | "
                  f"Elapsed: {elapsed:.0f}s | ETA: {eta:.0f}s")
        self.lbl_progress_detail.config(text=detail)

    def _gui_loop(self):
        # Process log messages
        try:
            while True:
                msg = self.log_queue.get_nowait()
                self._log(msg)
        except Empty:
            pass

        # Process status updates
        try:
            while True:
                status = self.status_queue.get_nowait()
                s = status.get('status', '')
                if s == 'phase1':
                    self.lbl_status.config(text="● Connecting...", fg='yellow')
                elif s == 'phase2_scan':
                    self.lbl_status.config(text="● Scanning...", fg='yellow')
                elif s == 'phase2_identify':
                    self.lbl_status.config(text="● OAD: Identifying...", fg=COLORS['accent3'])
                elif s == 'phase2_transfer':
                    self.lbl_status.config(text="● OAD: Transferring...", fg=COLORS['warning'])
                elif s == 'phase2_enable':
                    self.lbl_status.config(text="● OAD: Enabling...", fg=COLORS['accent3'])
                elif s == 'complete':
                    self.lbl_status.config(text="● UPDATE COMPLETE!", fg=COLORS['accent2'])
                    self.btn_start.config(state=tk.NORMAL)
                    self.btn_cancel.config(state=tk.DISABLED)
                elif s == 'error':
                    self.lbl_status.config(text=f"● ERROR: {status.get('error', '?')}", fg='red')
                    self.btn_start.config(state=tk.NORMAL)
                    self.btn_cancel.config(state=tk.DISABLED)
                elif s == 'keyrot_connecting':
                    self.lbl_keyrot_status.config(text="● Connecting...", fg='yellow')
                elif s == 'keyrot_sending':
                    self.lbl_keyrot_status.config(text="● Sending packet...", fg=COLORS['warning'])
                elif s == 'keyrot_ok':
                    ver = status.get('key_version', '?')
                    self.lbl_keyrot_status.config(
                        text=f"● KEY ROTATED OK — keyVersion={ver}. Now do OAD with new-key-signed firmware!",
                        fg=COLORS['accent2'])
                    self.btn_keyrot.config(state=tk.NORMAL)
                    messagebox.showinfo(
                        "Key Rotation Successful",
                        f"Key rotated to version {ver}.\n\n"
                        f"The device is still running.\n\n"
                        f"NEXT STEP: Go to the OAD tab and send firmware\n"
                        f"signed with the new key (28afd5f2...).\n\n"
                        f"The device reboots only when OAD completes.\n"
                        f"Do NOT power cycle the device before OAD is done."
                    )
                elif s == 'keyrot_error':
                    err = status.get('error', '?')
                    self.lbl_keyrot_status.config(text=f"● FAILED: {err}", fg='red')
                    self.btn_keyrot.config(state=tk.NORMAL)
        except Empty:
            pass

        # Process progress updates
        try:
            while True:
                info = self.progress_queue.get_nowait()
                self._update_progress(info)
        except Empty:
            pass

        self.root.after(100, self._gui_loop)


# ==============================================================================
# MAIN
# ==============================================================================

if __name__ == "__main__":
    root = tk.Tk()
    app = OADUpdaterApp(root)
    root.mainloop()
