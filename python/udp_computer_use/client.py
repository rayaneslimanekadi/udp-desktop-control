from __future__ import annotations

import socket
import time
import uuid

from .protocol import (
    DEFAULT_DATAGRAM, KIND_REQUEST, KIND_RESPONSE, ProtocolError,
    fragment, parse_packet, reassemble,
)


class AgentTimeout(TimeoutError):
    pass


class UdpAgentClient:
    def __init__(self, host: str = "127.0.0.1", port: int = 47992, *, timeout: float = 0.35,
                 retries: int = 3, datagram_size: int = DEFAULT_DATAGRAM) -> None:
        self.address = (socket.gethostbyname(host), port)
        self.timeout = timeout
        self.retries = retries
        self.datagram_size = datagram_size

    def request(self, payload: bytes) -> tuple[uuid.UUID, bytes]:
        request_id = uuid.uuid4()
        outgoing = fragment(KIND_REQUEST, request_id, payload, self.datagram_size)
        received = []
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16 * 1024 * 1024)
            sock.bind(("0.0.0.0", 0))
            for attempt in range(self.retries + 1):
                for datagram in outgoing:
                    sock.sendto(datagram, self.address)
                deadline = time.monotonic() + self.timeout * (1.5 ** attempt)
                while True:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        break
                    sock.settimeout(remaining)
                    try:
                        data, sender = sock.recvfrom(65_535)
                    except socket.timeout:
                        break
                    if sender != self.address:
                        continue
                    try:
                        packet = parse_packet(data)
                    except ProtocolError:
                        continue
                    if packet.kind != KIND_RESPONSE or packet.request_id != request_id:
                        continue
                    received.append(packet)
                    complete = reassemble(received, KIND_RESPONSE, request_id)
                    if complete is not None:
                        return request_id, complete
        raise AgentTimeout(f"desktop agent at {self.address[0]}:{self.address[1]} did not respond")
