from __future__ import annotations

import base64
import json
import os
import sys
from typing import Any

from .client import UdpAgentClient
from .protocol import COMMAND_CAPTURE, COMMAND_EXECUTE, COMMAND_STATUS, decode_response, encode_request

SERVER = {"name": "udp-computer-use", "version": "0.1.0"}
SUPPORTED_PROTOCOLS = {"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"}

COORDINATES = {
    "x": {"type": "integer", "description": "Virtual-desktop X coordinate."},
    "y": {"type": "integer", "description": "Virtual-desktop Y coordinate."},
}
CAPTURE_FIELDS = {
    "capture": {"type": "boolean", "default": True, "description": "Return a JPEG after the action."},
    "quality": {"type": "integer", "minimum": 20, "maximum": 95, "default": 80},
    "max_width": {"type": "integer", "minimum": 0, "maximum": 7680, "default": 1920},
    "settle_ms": {"type": "integer", "minimum": 0, "maximum": 5000, "default": 50},
}


def schema(properties: dict, required: list[str] | None = None) -> dict:
    return {"type": "object", "properties": properties, "required": required or [], "additionalProperties": False}


TOOLS = [
    {"name": "desktop_status", "description": "Check the Windows desktop agent and get virtual-screen bounds.", "inputSchema": schema({})},
    {"name": "desktop_screenshot", "description": "Capture the whole Windows virtual desktop or a rectangular region as JPEG.", "inputSchema": schema({
        "region": {"type": "object", "properties": {**COORDINATES, "width": {"type": "integer", "minimum": 1}, "height": {"type": "integer", "minimum": 1}}, "required": ["x", "y", "width", "height"], "additionalProperties": False},
        "quality": CAPTURE_FIELDS["quality"], "max_width": CAPTURE_FIELDS["max_width"],
    })},
    {"name": "desktop_click", "description": "Click any ordinary desktop application at virtual-screen coordinates.", "inputSchema": schema({
        **COORDINATES, "button": {"type": "string", "enum": ["left", "right", "middle"], "default": "left"},
        "count": {"type": "integer", "minimum": 1, "maximum": 3, "default": 1}, **CAPTURE_FIELDS,
    }, ["x", "y"])},
    {"name": "desktop_drag", "description": "Drag between two virtual-screen coordinates.", "inputSchema": schema({
        "from_x": COORDINATES["x"], "from_y": COORDINATES["y"], "to_x": COORDINATES["x"], "to_y": COORDINATES["y"],
        "button": {"type": "string", "enum": ["left", "right", "middle"], "default": "left"},
        "duration_ms": {"type": "integer", "minimum": 0, "maximum": 10000, "default": 250}, **CAPTURE_FIELDS,
    }, ["from_x", "from_y", "to_x", "to_y"])},
    {"name": "desktop_scroll", "description": "Scroll at a point. Positive Y scrolls up; positive X scrolls right.", "inputSchema": schema({
        **COORDINATES, "delta_x": {"type": "integer", "default": 0}, "delta_y": {"type": "integer", "default": 0}, **CAPTURE_FIELDS,
    }, ["x", "y"])},
    {"name": "desktop_type", "description": "Type Unicode text into the focused application.", "inputSchema": schema({
        "text": {"type": "string", "maxLength": 100000}, **CAPTURE_FIELDS,
    }, ["text"])},
    {"name": "desktop_key", "description": "Press or hold a named key with optional modifiers. Examples: enter, tab, escape, ctrl+c, f5.", "inputSchema": schema({
        "key": {"type": "string"}, "phase": {"type": "string", "enum": ["press", "down", "up"], "default": "press"},
        "modifiers": {"type": "array", "items": {"type": "string", "enum": ["ctrl", "alt", "shift", "win"]}, "uniqueItems": True}, **CAPTURE_FIELDS,
    }, ["key"])},
    {"name": "desktop_actions", "description": "Run up to 128 mouse, keyboard, text, scroll, or wait actions in one low-latency UDP round trip.", "inputSchema": schema({
        "actions": {"type": "array", "minItems": 1, "maxItems": 128, "items": {"type": "object", "description": "Action object. type is move, click, drag, scroll, key, type, or wait.", "required": ["type"]}},
        **CAPTURE_FIELDS,
    }, ["actions"])},
]


def _capture_options(args: dict) -> dict:
    return {"region": args.get("region"), "quality": args.get("quality", 80), "max_width": args.get("max_width", 1920)}


class Server:
    def __init__(self) -> None:
        self.token = os.environ.get("UDP_CU_TOKEN", "")
        self.client = UdpAgentClient(
            os.environ.get("UDP_CU_HOST", "127.0.0.1"),
            int(os.environ.get("UDP_CU_PORT", "47992")),
            timeout=float(os.environ.get("UDP_CU_TIMEOUT", "0.35")),
            retries=int(os.environ.get("UDP_CU_RETRIES", "3")),
        )

    def call_tool(self, name: str, args: dict) -> dict:
        if name == "desktop_status":
            payload = encode_request(self.token, COMMAND_STATUS)
        elif name == "desktop_screenshot":
            payload = encode_request(self.token, COMMAND_CAPTURE, capture_options=_capture_options(args))
        else:
            action = self._single_action(name, args) if name != "desktop_actions" else None
            actions = args.get("actions", []) if action is None else [action]
            payload = encode_request(
                self.token, COMMAND_EXECUTE, actions=actions,
                capture=args.get("capture", True), capture_options=_capture_options(args),
                settle_ms=int(args.get("settle_ms", 50)),
            )
        _, response_payload = self.client.request(payload)
        response = decode_response(response_payload)
        return self._tool_result(response)

    @staticmethod
    def _single_action(name: str, args: dict) -> dict:
        mapping = {
            "desktop_click": "click", "desktop_drag": "drag", "desktop_scroll": "scroll",
            "desktop_type": "type", "desktop_key": "key",
        }
        if name not in mapping:
            raise ValueError(f"unknown tool: {name}")
        action = {key: value for key, value in args.items() if key not in CAPTURE_FIELDS and key != "region"}
        action["type"] = mapping[name]
        return action

    @staticmethod
    def _tool_result(response: dict) -> dict:
        screenshot = response.pop("screenshot")
        content: list[dict[str, Any]] = [{"type": "text", "text": json.dumps(response, separators=(",", ":"))}]
        if screenshot:
            content.append({
                "type": "image", "mimeType": screenshot["mime_type"],
                "data": base64.b64encode(screenshot["data"]).decode("ascii"),
            })
        return {"content": content, "isError": not response["ok"]}

    def _handle(self, message: dict) -> dict | None:
        if "id" not in message:
            return None
        request_id = message["id"]
        method = message.get("method")
        try:
            if method == "initialize":
                requested = message.get("params", {}).get("protocolVersion", "2025-06-18")
                version = requested if requested in SUPPORTED_PROTOCOLS else "2025-06-18"
                result = {"protocolVersion": version, "capabilities": {"tools": {"listChanged": False}}, "serverInfo": SERVER}
            elif method == "ping":
                result = {}
            elif method == "tools/list":
                result = {"tools": TOOLS}
            elif method == "tools/call":
                params = message.get("params", {})
                result = self.call_tool(params.get("name", ""), params.get("arguments") or {})
            else:
                return {"jsonrpc": "2.0", "id": request_id, "error": {"code": -32601, "message": f"method not found: {method}"}}
            return {"jsonrpc": "2.0", "id": request_id, "result": result}
        except Exception as exc:
            return {"jsonrpc": "2.0", "id": request_id, "error": {"code": -32000, "message": str(exc)}}

    def run(self) -> int:
        for line in sys.stdin:
            try:
                message = json.loads(line)
                response = self._handle(message)
            except Exception as exc:
                response = {"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": str(exc)}}
            if response is not None:
                sys.stdout.write(json.dumps(response, separators=(",", ":")) + "\n")
                sys.stdout.flush()
        return 0


def main() -> int:
    return Server().run()


if __name__ == "__main__":
    raise SystemExit(main())
