#!/usr/bin/env python3
"""Waschbaer Slicer: stands in for the implicit FTPS server of a printer (test_storage.cpp).

Usage: fake_ftps.py <port> <cert.pem> <key.pem> <folder> [p1]
User bblp, password 12345678. With "p1" it behaves like a P1S: no EPSV, no FEAT
and no REST, so files can only be read from the start. Only for tests.
"""
import os, socket, ssl, sys, threading, time

port, cert, key, root = int(sys.argv[1]), sys.argv[2], sys.argv[3], os.path.realpath(sys.argv[4])
p1 = sys.argv[5:] == ["p1"]
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(cert, key)


def local(path):
    full = os.path.realpath(os.path.join(root, path.lstrip("/")))
    return full if full == root or full.startswith(root + os.sep) else os.path.join(root, "missing")


def serve(raw):
    try:
        c = ctx.wrap_socket(raw, server_side=True)
        f = c.makefile("r", encoding="utf-8", newline="\r\n")
        say = lambda s: c.sendall((s + "\r\n").encode())
        say("220 fake printer")
        user, rest, listener, ok = "", 0, None, False

        def data():
            s, _ = listener.accept()
            return ctx.wrap_socket(s, server_side=True)

        for line in f:
            cmd, _, arg = line.rstrip("\r\n").partition(" ")
            cmd = cmd.upper()
            print("PASS ****" if cmd == "PASS" else line.rstrip(), flush=True)
            if cmd == "USER":
                user = arg
                say("331 password")
            elif cmd == "PASS":
                ok = (user, arg) == ("bblp", "12345678")
                say("230 ok" if ok else "530 wrong")
            elif not ok and cmd != "QUIT":
                say("530 log in first")
            elif cmd in ("PBSZ", "PROT", "TYPE", "NOOP"):
                say("200 ok")
            elif cmd == "PWD":
                say('257 "/"')
            elif cmd == "PASV":
                listener = listener or socket.create_server(("127.0.0.1", 0))
                n = listener.getsockname()[1]
                say("227 (127,0,0,1,%d,%d)" % (n >> 8, n & 255))
            elif cmd == "SIZE":
                say("213 %d" % os.path.getsize(local(arg)) if os.path.isfile(local(arg)) else "550 no")
            elif cmd == "REST" and not p1:
                rest = int(arg)
                say("350 ok")
            elif cmd == "DELE":
                if os.path.isfile(local(arg)):
                    os.remove(local(arg))
                    say("250 deleted")
                else:
                    say("550 no")
            elif cmd in ("LIST", "RETR"):
                path = local(arg)
                if not (os.path.isdir(path) if cmd == "LIST" else os.path.isfile(path)):
                    say("550 no")
                    continue
                say("150 here")
                d = data()
                try:
                    if cmd == "LIST":
                        for n in sorted(os.listdir(path)):
                            st = os.stat(os.path.join(path, n))
                            kind = "d" if os.path.isdir(os.path.join(path, n)) else "-"
                            d.sendall(("%srw-rw-rw-   1 root  root  %d %s %s\r\n" % (kind, st.st_size, time.strftime("%b %d %H:%M", time.localtime(st.st_mtime)), n)).encode())
                    else:
                        with open(path, "rb") as h:
                            h.seek(rest)
                            while True:
                                b = h.read(16384)
                                if not b:
                                    break
                                d.sendall(b)
                    d.unwrap().close()
                    say("226 done")
                except OSError:
                    if p1:
                        break  # hangs up, as a P1S does
                    say("426 stopped")
                rest = 0
            elif cmd == "QUIT":
                say("221 bye")
                break
            else:
                say("502 ")
        c.close()
    except (OSError, ValueError):
        pass


server = socket.create_server(("127.0.0.1", port))
while True:
    threading.Thread(target=serve, args=(server.accept()[0],), daemon=True).start()
