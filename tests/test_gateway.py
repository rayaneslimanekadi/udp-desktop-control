import json
import random
import socket
import threading
import unittest
import uuid

from udp_computer_use.client import UdpAgentClient
from udp_computer_use.mcp_server import Server
from udp_computer_use.protocol import (
    KIND_REQUEST, KIND_RESPONSE, ProtocolError, Reader, Writer,
    fragment, parse_packet, reassemble,
)


class RetryAgent(threading.Thread):
    def __init__(self):
        super().__init__(daemon=True)
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.bind(("127.0.0.1", 0))
        self.port = self.socket.getsockname()[1]
        self.ids = []

    def run(self):
        packets = []
        while len(self.ids) < 2:
            data, sender = self.socket.recvfrom(65535)
            packet = parse_packet(data)
            self.ids.append(packet.request_id)
            packets.append(packet)
            request = reassemble(packets, KIND_REQUEST, packet.request_id)
            if len(self.ids) == 2 and request is not None:
                for response in fragment(KIND_RESPONSE, packet.request_id, b"response"):
                    self.socket.sendto(response, sender)
        self.socket.close()


class FakeClient:
    def __init__(self, payload):
        self.payload = payload

    def request(self, request):
        return None, self.payload


def response_payload(with_image=False):
    writer = Writer()
    writer.u8(1); writer.text16("")
    writer.i32(-1920); writer.i32(0); writer.u32(3840); writer.u32(1080)
    writer.text16("windows"); writer.u64(1234); writer.u8(1 if with_image else 0)
    if with_image:
        image = b"\xff\xd8\xff\xd9"
        writer.u32(10); writer.u32(5); writer.text16("image/jpeg")
        writer.u32(len(image)); writer.raw(image)
    return writer.bytes()


class GatewayTests(unittest.TestCase):
    def test_fragment_round_trip_out_of_order_with_duplicate(self):
        request_id = uuid.uuid4()
        payload = bytes(range(256)) * 50
        packets = [parse_packet(item) for item in fragment(KIND_RESPONSE, request_id, payload)]
        packets.append(packets[0])
        random.Random(7).shuffle(packets)
        self.assertEqual(reassemble(packets, KIND_RESPONSE, request_id), payload)

    def test_corruption_is_rejected(self):
        datagram = bytearray(fragment(KIND_RESPONSE, uuid.uuid4(), b"payload")[0])
        datagram[-1] ^= 1
        with self.assertRaisesRegex(ProtocolError, "checksum"):
            parse_packet(datagram)

    def test_binary_values(self):
        writer = Writer()
        writer.u8(7); writer.u16(500); writer.i32(-42); writer.text16("héllo")
        reader = Reader(writer.bytes())
        self.assertEqual((reader.u8(), reader.u16(), reader.i32(), reader.text16()), (7, 500, -42, "héllo"))
        reader.finish()

    def test_retry_keeps_request_id_for_idempotency(self):
        agent = RetryAgent(); agent.start()
        request_id, response = UdpAgentClient("127.0.0.1", agent.port, timeout=0.03, retries=2).request(b"request")
        agent.join(1)
        self.assertEqual(response, b"response")
        self.assertEqual(agent.ids, [request_id, request_id])

    def test_tools_and_screenshot_content(self):
        server = Server(); server.client = FakeClient(response_payload(True))
        listed = server._handle({"jsonrpc": "2.0", "id": 1, "method": "tools/list"})
        self.assertIn("desktop_actions", [tool["name"] for tool in listed["result"]["tools"]])
        called = server._handle({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "desktop_screenshot", "arguments": {}}})
        content = called["result"]["content"]
        self.assertEqual(content[1]["type"], "image")
        self.assertEqual(json.loads(content[0]["text"])["desktop"]["x"], -1920)


if __name__ == "__main__":
    unittest.main()
