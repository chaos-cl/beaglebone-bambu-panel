#!/usr/bin/env python3
"""Minimal implicit-FTPS stand-in for an A1 mini file server (Python 3 stdlib only).

usage: sudo mock_ftps_server.py ROOT CERT KEY [PORT=990]

Serves a read-only FTP view of ROOT over implicit TLS on PORT with user bblp /
access code from tests:  --code is passed by the client, we accept any password that
matches the value hard-coded below (bblp/test1234). Implements the commands libcurl
needs for a download: USER, PASS, TYPE, PWD, CWD, EPSV, PASV, SIZE, RETR, QUIT.
"""
import os
import socket
import ssl
import sys
import threading

USER, PASSWORD = "bblp", "test1234"


def send(ctrl, text):
    ctrl.sendall(("%s\r\n" % text).encode())


def data_connection(host, port, ctx):
    ds = socket.socket()
    ds.settimeout(30)
    ds.bind((host, 0))
    ds.listen(1)
    reply_port = ds.getsockname()[1]
    return ds, reply_port


def serve_client(ctrl, root, ctx):
    print("serve_client: root=%r argv-check=%r" % (root, sys.argv[1:2]), flush=True)
    ctrl = ctx.wrap_socket(ctrl, server_side=True)
    host, _ = ctrl.getsockname()
    cwd = "/"
    ds_sock = None
    ds_port = 0
    try:
        send(ctrl, "220 bambu mock FTPS ready")
        for line in ctrl.makefile("rb"):
            cmd = line.decode("latin1").strip()
            if not cmd:
                continue
            print("cmd:", cmd, flush=True)
            verb = cmd.split(" ")[0].upper()
            arg = cmd[len(verb):].strip()
            if verb == "USER":
                send(ctrl, "331 password required" if arg == USER else "530 unknown user")
            elif verb == "PASS":
                send(ctrl, "230 logged in" if arg == PASSWORD else "530 wrong password")
            elif verb == "AUTH":
                send(ctrl, "500 TLS already active")
            elif verb == "PBSZ":
                send(ctrl, "200 PBSZ=0")   # required before PROT; always 0 with TLS
            elif verb == "PROT":
                send(ctrl, "200 protection level set to %s" % (arg or "P"))
            elif verb == "TYPE":
                send(ctrl, "200 type set")
            elif verb == "PWD":
                send(ctrl, '257 "%s" is current' % cwd)
            elif verb == "CWD":
                path = os.path.normpath(os.path.join(root, cwd.lstrip("/"), arg.lstrip("/")))
                print("  CWD ->", path, "isdir:", os.path.isdir(path), flush=True)
                if os.path.isdir(path):
                    cwd = os.path.join(cwd, arg.lstrip("/"))
                    send(ctrl, "250 ok")
                else:
                    send(ctrl, "550 no such directory")
            elif verb in ("EPSV", "PASV"):
                if ds_sock:
                    ds_sock.close()
                ds_sock, p = data_connection(host, 0, None)
                ds_port = p
                if verb == "EPSV":
                    send(ctrl, "229 entering passive mode (|||%d|)" % p)
                else:
                    a, b = p // 256, p % 256
                    ip = host.split(".") + [str(a), str(b)]
                    send(ctrl, "227 entering passive mode (%s)" % ",".join(ip))
            elif verb == "SIZE":
                path = os.path.normpath(os.path.join(root, cwd.lstrip("/"), arg.lstrip("/")))
                print("  SIZE ->", path, "isfile:", os.path.isfile(path), flush=True)
                if os.path.isfile(path):
                    send(ctrl, "213 %d" % os.path.getsize(path))
                else:
                    send(ctrl, "550 no such file")
            elif verb == "RETR":
                path = os.path.normpath(os.path.join(root, cwd.lstrip("/"), arg.lstrip("/")))
                print("  RETR ->", path, "isfile:", os.path.isfile(path), flush=True)
                if not os.path.isfile(path):
                    send(ctrl, "550 no such file")
                    continue
                send(ctrl, "150 opening data connection")
                try:
                    conn = ds_sock.accept()[0] if ds_sock else None
                    conn = ctx.wrap_socket(conn, server_side=True)
                    with open(path, "rb") as f:
                        while True:
                            chunk = f.read(65536)
                            if not chunk:
                                break
                            conn.sendall(chunk)
                    conn.close()
                    send(ctrl, "226 transfer complete")
                except Exception as exc:
                    send(ctrl, "426 transfer failed: %s" % exc)
                if ds_sock:
                    ds_sock.close()
                    ds_sock = None
            elif verb == "LIST":
                send(ctrl, "150 opening data connection")
                try:
                    conn = ds_sock.accept()[0] if ds_sock else None
                    conn = ctx.wrap_socket(conn, server_side=True)
                    path = os.path.normpath(os.path.join(root, cwd))
                    for name in os.listdir(path):
                        p = os.path.join(path, name)
                        size = os.path.getsize(p) if os.path.isfile(p) else 0
                        conn.sendall(("-rwxrwxrwx 1 0 0 %12d Jan 01 00:00 %s\r\n" % (size, name)).encode())
                    conn.close()
                    send(ctrl, "226 transfer complete")
                except Exception as exc:
                    send(ctrl, "426 transfer failed: %s" % exc)
                if ds_sock:
                    ds_sock.close()
                    ds_sock = None
            elif verb == "QUIT":
                send(ctrl, "221 bye")
                break
            else:
                send(ctrl, "502 not implemented (%s)" % cmd)
    except (ssl.SSLError, OSError):
        pass
    finally:
        if ds_sock:
            ds_sock.close()
        try:
            ctrl.close()
        except OSError:
            pass


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    root, cert, key = sys.argv[1], sys.argv[2], sys.argv[3]
    port = int(sys.argv[4]) if len(sys.argv) > 4 else 990
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert, key)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))
    srv.listen(4)
    print("implicit FTPS on 0.0.0.0:%d serving %s (bblp/%s)" % (port, root, PASSWORD), flush=True)
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=serve_client, args=(conn, root, ctx), daemon=True).start()


if __name__ == "__main__":
    main()
