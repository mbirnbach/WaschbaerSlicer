#!/usr/bin/env python3
"""Stand-in for the camera of a P1/A1 printer: JPEG pictures over TLS.

usage: fake_p1_camera.py <port> <cert.pem> <key.pem> <picture.jpg> [seconds between pictures]
Accepts the user bblp with the access code 12345678 and hangs up on anything else.
"""
import socket, ssl, struct, sys, time

port, cert, key, picture = int(sys.argv[1]), sys.argv[2], sys.argv[3], open(sys.argv[4], "rb").read()
pause = float(sys.argv[5]) if len(sys.argv) > 5 else 0.5
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)
srv = socket.create_server(("127.0.0.1", port))
while True:
    raw, _ = srv.accept()
    try:
        with ctx.wrap_socket(raw, server_side=True) as c:
            login = b""
            while len(login) < 80 and (part := c.recv(80 - len(login))):
                login += part
            expected = struct.pack("<IIII32s32s", 0x40, 0x3000, 0, 0, b"bblp", b"12345678")
            print("login", "ok" if login == expected else "refused", flush=True)
            while login == expected:
                c.sendall(struct.pack("<IIII", len(picture), 0, 1, 0) + picture)
                time.sleep(pause)
    except OSError as e:
        print("connection closed:", type(e).__name__, flush=True)
