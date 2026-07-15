from __future__ import annotations

import binascii
import struct
import uuid
from dataclasses import dataclass
from typing import Iterable

MAGIC = b"UCU1"
VERSION = 1
KIND_REQUEST = 1
KIND_RESPONSE = 2
HEADER = struct.Struct("!4sBBH16sHHII")
HEADER_SIZE = HEADER.size
DEFAULT_DATAGRAM = 1200
MAX_MESSAGE = 16 * 1024 * 1024
MAX_FRAGMENTS = 16_384


class ProtocolError(ValueError):
    pass


@dataclass(frozen=True)
class Packet:
    kind: int
    request_id: uuid.UUID
    sequence: int
    fragment_count: int
    payload: bytes


def fragment(kind: int, request_id: uuid.UUID, payload: bytes, datagram_size: int = DEFAULT_DATAGRAM) -> list[bytes]:
    if kind not in (KIND_REQUEST, KIND_RESPONSE):
        raise ProtocolError("invalid packet kind")
    if len(payload) > MAX_MESSAGE:
        raise ProtocolError("message exceeds 16 MiB")
    chunk_size = datagram_size - HEADER_SIZE
    if chunk_size <= 0:
        raise ProtocolError("datagram size is too small")
    count = max(1, (len(payload) + chunk_size - 1) // chunk_size)
    if count > MAX_FRAGMENTS:
        raise ProtocolError("too many fragments")
    result: list[bytes] = []
    for sequence in range(count):
        chunk = payload[sequence * chunk_size : (sequence + 1) * chunk_size]
        header = HEADER.pack(
            MAGIC,
            VERSION,
            kind,
            HEADER_SIZE,
            request_id.bytes,
            sequence,
            count,
            len(chunk),
            binascii.crc32(chunk) & 0xFFFFFFFF,
        )
        result.append(header + chunk)
    return result


def parse_packet(data: bytes) -> Packet:
    if len(data) < HEADER_SIZE:
        raise ProtocolError("truncated header")
    magic, version, kind, header_size, request_raw, sequence, count, length, checksum = HEADER.unpack_from(data)
    if magic != MAGIC or version != VERSION or header_size != HEADER_SIZE:
        raise ProtocolError("unsupported packet header")
    if kind not in (KIND_REQUEST, KIND_RESPONSE) or count == 0 or sequence >= count or count > MAX_FRAGMENTS:
        raise ProtocolError("invalid fragment metadata")
    payload = data[HEADER_SIZE:]
    if len(payload) != length:
        raise ProtocolError("invalid payload length")
    if (binascii.crc32(payload) & 0xFFFFFFFF) != checksum:
        raise ProtocolError("checksum mismatch")
    return Packet(kind, uuid.UUID(bytes=request_raw), sequence, count, payload)


def reassemble(packets: Iterable[Packet], kind: int, request_id: uuid.UUID) -> bytes | None:
    pieces: dict[int, bytes] = {}
    count: int | None = None
    total = 0
    for packet in packets:
        if packet.kind != kind or packet.request_id != request_id:
            continue
        if count is None:
            count = packet.fragment_count
        elif count != packet.fragment_count:
            raise ProtocolError("fragment count changed")
        old = pieces.get(packet.sequence)
        if old is not None and old != packet.payload:
            raise ProtocolError("conflicting duplicate fragment")
        if old is None:
            pieces[packet.sequence] = packet.payload
            total += len(packet.payload)
            if total > MAX_MESSAGE:
                raise ProtocolError("message exceeds 16 MiB")
    if count is None or len(pieces) != count:
        return None
    return b"".join(pieces[i] for i in range(count))


class Writer:
    def __init__(self) -> None:
        self.data = bytearray()

    def u8(self, value: int) -> None:
        self.data += struct.pack("!B", value)

    def u16(self, value: int) -> None:
        self.data += struct.pack("!H", value)

    def u32(self, value: int) -> None:
        self.data += struct.pack("!I", value)

    def u64(self, value: int) -> None:
        self.data += struct.pack("!Q", value)

    def i32(self, value: int) -> None:
        self.data += struct.pack("!i", value)

    def raw(self, value: bytes) -> None:
        self.data += value

    def text16(self, value: str) -> None:
        encoded = value.encode("utf-8")
        if len(encoded) > 65_535:
            raise ProtocolError("string is too long")
        self.u16(len(encoded))
        self.raw(encoded)

    def text32(self, value: str) -> None:
        encoded = value.encode("utf-8")
        self.u32(len(encoded))
        self.raw(encoded)

    def bytes(self) -> bytes:
        return bytes(self.data)


class Reader:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.offset = 0

    def _take(self, size: int) -> bytes:
        if size < 0 or self.offset + size > len(self.data):
            raise ProtocolError("truncated message")
        value = self.data[self.offset : self.offset + size]
        self.offset += size
        return value

    def u8(self) -> int:
        return struct.unpack("!B", self._take(1))[0]

    def u16(self) -> int:
        return struct.unpack("!H", self._take(2))[0]

    def u32(self) -> int:
        return struct.unpack("!I", self._take(4))[0]

    def u64(self) -> int:
        return struct.unpack("!Q", self._take(8))[0]

    def i32(self) -> int:
        return struct.unpack("!i", self._take(4))[0]

    def raw(self, size: int) -> bytes:
        return self._take(size)

    def text16(self) -> str:
        return self._take(self.u16()).decode("utf-8")

    def text32(self) -> str:
        return self._take(self.u32()).decode("utf-8")

    def finish(self) -> None:
        if self.offset != len(self.data):
            raise ProtocolError("trailing message data")


COMMAND_STATUS = 1
COMMAND_CAPTURE = 2
COMMAND_EXECUTE = 3

ACTION_MOVE = 1
ACTION_CLICK = 2
ACTION_DRAG = 3
ACTION_SCROLL = 4
ACTION_KEY = 5
ACTION_TYPE = 6
ACTION_WAIT = 7

BUTTONS = {"left": 1, "right": 2, "middle": 3}
PHASES = {"press": 1, "down": 2, "up": 3}
MODIFIERS = {"ctrl": 1, "alt": 2, "shift": 4, "win": 8}


def _capture_options(writer: Writer, options: dict | None) -> None:
    options = options or {}
    region = options.get("region")
    writer.u8(1 if region else 0)
    if region:
        writer.i32(int(region["x"]))
        writer.i32(int(region["y"]))
        writer.u32(int(region["width"]))
        writer.u32(int(region["height"]))
    writer.u8(int(options.get("quality", 80)))
    writer.u32(int(options.get("max_width", 0)))


def encode_request(token: str, command: int, *, actions: list[dict] | None = None,
                   capture: bool = False, capture_options: dict | None = None,
                   settle_ms: int = 50) -> bytes:
    writer = Writer()
    writer.text16(token)
    writer.u8(command)
    if command == COMMAND_CAPTURE:
        _capture_options(writer, capture_options)
    elif command == COMMAND_EXECUTE:
        actions = actions or []
        if len(actions) > 128:
            raise ProtocolError("at most 128 actions are allowed")
        writer.u16(len(actions))
        for action in actions:
            _encode_action(writer, action)
        writer.u8(1 if capture else 0)
        if capture:
            _capture_options(writer, capture_options)
        writer.u32(settle_ms)
    elif command != COMMAND_STATUS:
        raise ProtocolError("unknown command")
    return writer.bytes()


def _encode_action(writer: Writer, action: dict) -> None:
    kind = action.get("type")
    if kind == "move":
        writer.u8(ACTION_MOVE)
        writer.i32(int(action["x"])); writer.i32(int(action["y"])); writer.u32(int(action.get("duration_ms", 0)))
    elif kind == "click":
        writer.u8(ACTION_CLICK)
        writer.i32(int(action["x"])); writer.i32(int(action["y"]))
        writer.u8(BUTTONS[action.get("button", "left")]); writer.u8(int(action.get("count", 1)))
    elif kind == "drag":
        writer.u8(ACTION_DRAG)
        for field in ("from_x", "from_y", "to_x", "to_y"):
            writer.i32(int(action[field]))
        writer.u8(BUTTONS[action.get("button", "left")]); writer.u32(int(action.get("duration_ms", 250)))
    elif kind == "scroll":
        writer.u8(ACTION_SCROLL)
        for field in ("x", "y", "delta_x", "delta_y"):
            writer.i32(int(action.get(field, 0)))
    elif kind == "key":
        writer.u8(ACTION_KEY); writer.text16(str(action["key"])); writer.u8(PHASES[action.get("phase", "press")])
        mask = 0
        for modifier in action.get("modifiers", []):
            mask |= MODIFIERS[modifier]
        writer.u8(mask)
    elif kind == "type":
        writer.u8(ACTION_TYPE); writer.text32(str(action["text"]))
    elif kind == "wait":
        writer.u8(ACTION_WAIT); writer.u32(int(action["duration_ms"]))
    else:
        raise ProtocolError(f"unknown action type: {kind}")


def decode_response(payload: bytes) -> dict:
    reader = Reader(payload)
    ok = bool(reader.u8())
    error = reader.text16()
    result = {
        "ok": ok,
        "error": error,
        "desktop": {
            "x": reader.i32(), "y": reader.i32(),
            "width": reader.u32(), "height": reader.u32(),
        },
        "platform": reader.text16(),
        "elapsed_us": reader.u64(),
        "screenshot": None,
    }
    if reader.u8():
        result["screenshot"] = {
            "width": reader.u32(), "height": reader.u32(),
            "mime_type": reader.text16(),
            "data": reader.raw(reader.u32()),
        }
    reader.finish()
    return result
