#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""最小 nscd 协议服务端，只为验 hinit 的 run-as 外部后端这条路。

它不实现 nscd 的全部能力：只有 passwd / group 的点查和 getgrouplist，够
svcid.c 用，也够 CI 在 Alpine 里把那条路真跑一遍。要完整的（含枚举、shadow）
用 sd-nssd。

协议按 musl 1.2.5 的读法：
  请求  三个 host-order int32（version, type, key 长度）+ 带终止符的 key
  应答  passwd 9 字 + 五个字符串；group 6 字 + 成员长度表 + 字符串块；
        getgrouplist 3 字 + gids。未找到时回同样字数的 found=0 头。
"""
import argparse
import os
import socket
import struct
import sys

VERSION = 2
GETPWBYNAME, GETPWBYUID, GETGRBYNAME, GETGRBYGID, GETINITGR = 0, 1, 2, 3, 15


def read_passwd(path):
    db = {}
    with open(path) as f:
        for line in f:
            p = line.rstrip("\n").split(":")
            if len(p) >= 7:
                db[p[0]] = {"name": p[0], "pw": p[1], "uid": int(p[2]),
                            "gid": int(p[3]), "gecos": p[4], "dir": p[5],
                            "shell": p[6]}
    return db


def read_group(path):
    db = {}
    with open(path) as f:
        for line in f:
            p = line.rstrip("\n").split(":")
            if len(p) >= 4:
                db[p[0]] = {"name": p[0], "pw": p[1], "gid": int(p[2]),
                            "members": [m for m in p[3].split(",") if m]}
    return db


def pw_reply(e):
    if e is None:
        return struct.pack("9i", VERSION, 0, 0, 0, 0, 0, 0, 0, 0)
    f = [s.encode() + b"\0" for s in
         (e["name"], e["pw"], e["gecos"], e["dir"], e["shell"])]
    hdr = struct.pack("9i", VERSION, 1, len(f[0]), len(f[1]), e["uid"], e["gid"],
                      len(f[2]), len(f[3]), len(f[4]))
    return hdr + b"".join(f)


def gr_reply(e):
    if e is None:
        return struct.pack("6i", VERSION, 0, 0, 0, 0, 0)
    n = e["name"].encode() + b"\0"
    p = e["pw"].encode() + b"\0"
    mem = [m.encode() + b"\0" for m in e["members"]]
    hdr = struct.pack("6i", VERSION, 1, len(n), len(p), e["gid"], len(mem))
    lens = b"".join(struct.pack("i", len(m)) for m in mem)
    return hdr + lens + n + p + b"".join(mem)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--socket", required=True)
    ap.add_argument("--passwd", required=True)
    ap.add_argument("--group", required=True)
    a = ap.parse_args()

    pw = read_passwd(a.passwd)
    gr = read_group(a.group)

    try:
        os.unlink(a.socket)
    except FileNotFoundError:
        pass

    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(a.socket)
    os.chmod(a.socket, 0o666)
    srv.listen(16)
    print("listening", a.socket, flush=True)

    while True:
        c, _ = srv.accept()
        with c:
            try:
                hdr = c.recv(12)
                if len(hdr) != 12:
                    continue
                version, typ, klen = struct.unpack("3i", hdr)
                if version != VERSION or klen < 1 or klen > 256:
                    continue
                key = b""
                while len(key) < klen:
                    k = c.recv(klen - len(key))
                    if not k:
                        break
                    key += k
                if len(key) != klen or key[-1] != 0:
                    continue
                name = key[:-1].decode(errors="replace")

                if typ == GETPWBYNAME:
                    c.sendall(pw_reply(pw.get(name)))
                elif typ == GETPWBYUID:
                    hit = next((e for e in pw.values()
                                if str(e["uid"]) == name), None)
                    c.sendall(pw_reply(hit))
                elif typ == GETGRBYNAME:
                    c.sendall(gr_reply(gr.get(name)))
                elif typ == GETGRBYGID:
                    hit = next((e for e in gr.values()
                                if str(e["gid"]) == name), None)
                    c.sendall(gr_reply(hit))
                elif typ == GETINITGR:
                    gid = pw[name]["gid"] if name in pw else 0
                    c.sendall(struct.pack("4i", VERSION, 1, 1, gid))
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
