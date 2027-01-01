#!/usr/bin/env python3
"""Minimal aioquic HTTP/3 server used by scripts/http3-selftest.sh.

Listens on 127.0.0.1:<port> with ALPN h3 and answers GET requests on the
client's request stream. Optional H3_CIPHER=chacha forces the ChaCha20 suite.
"""
import asyncio
import os
import sys

from aioquic.asyncio import serve
from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.quic.configuration import QuicConfiguration
from aioquic.h3.connection import H3Connection
from aioquic.h3.events import HeadersReceived

BODY = (b"<html><body><h1>Hello from HTTP/3 / QUIC!</h1>"
        b"<p>Novus OS test page.</p></body></html>")


class H3Server(QuicConnectionProtocol):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self._http = H3Connection(self._quic)
        self._responded = set()

    def quic_event_received(self, event):
        try:
            events = self._http.handle_event(event)
        except Exception as exc:  # pragma: no cover - diagnostic output only
            print("[srv] h3 error: %r" % (exc,), file=sys.stderr, flush=True)
            return
        for he in events:
            if not isinstance(he, HeadersReceived):
                continue
            hdrs = dict(he.headers)
            print("[srv] headers stream=%d %r" % (he.stream_id, he.headers),
                  file=sys.stderr, flush=True)
            if he.stream_id in self._responded:
                continue
            self._responded.add(he.stream_id)
            path = hdrs.get(b":path", b"/")
            cookie = hdrs.get(b"cookie", b"")
            if path == b"/redirect":
                self._http.send_headers(stream_id=he.stream_id, headers=[
                    (b":status", b"302"),
                    (b"location", b"/"),
                    (b"x-req-cookie", cookie),
                    (b"content-length", b"0"),
                ])
                self._http.send_data(stream_id=he.stream_id, data=b"",
                                     end_stream=True)
            elif path == b"/big":
                body = b"X" * 5000
                self._http.send_headers(stream_id=he.stream_id, headers=[
                    (b":status", b"200"),
                    (b"content-type", b"text/plain"),
                    (b"x-req-cookie", cookie),
                    (b"content-length", str(len(body)).encode()),
                ])
                self._http.send_data(stream_id=he.stream_id, data=body,
                                     end_stream=True)
            else:
                self._http.send_headers(stream_id=he.stream_id, headers=[
                    (b":status", b"200"),
                    (b"content-type", b"text/html; charset=utf-8"),
                    (b"x-test", b"h3-ok"),
                    (b"x-req-cookie", cookie),
                    (b"content-length", str(len(BODY)).encode()),
                ])
                self._http.send_data(stream_id=he.stream_id, data=BODY,
                                     end_stream=True)
            self.transmit()


async def main():
    port = int(sys.argv[1])
    cert = sys.argv[2]
    key = sys.argv[3]
    cfg = QuicConfiguration(is_client=False, alpn_protocols=["h3"])
    if os.environ.get("H3_CIPHER") == "chacha":
        from aioquic.tls import CipherSuite
        cfg.cipher_suites = [CipherSuite.TLS_CHACHA20_POLY1305_SHA256]
    cfg.load_cert_chain(cert, key)
    await serve("127.0.0.1", port, configuration=cfg,
                create_protocol=H3Server)
    print("[srv] listening on %d" % port, file=sys.stderr, flush=True)
    await asyncio.Future()


if __name__ == "__main__":
    asyncio.run(main())
