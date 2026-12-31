#!/usr/bin/env python3
"""Dump the running game's memory (decrypted eboot) via GhostPatch.

Uses GET /api/status to find the running game's base/size (or explicit
--base/--size) and reads the module with GET /api/read?backend=mdbg in
64 KiB chunks, falling back to page-aligned 4 KiB reads when a chunk fails
(unmapped holes are zero-filled and reported). Each request is bound to the
original target pid so a game restart cannot mix two processes.

Example:
    python tools/dump_mem.py --host 192.168.1.50 \
        --out eboot.decrypted.mem
"""

import argparse
import json
import sys
import time
import urllib.parse
import urllib.request

CHUNK = 0x10000
PAGE = 0x1000


def parse_int(s):
    return int(s, 0) if isinstance(s, str) else int(s)


def make_opener():
    # Never route LAN requests through a system proxy.
    return urllib.request.build_opener(urllib.request.ProxyHandler({}))


def http_json(opener, url, timeout):
    with opener.open(url, timeout=timeout) as r:
        raw = r.read()
    return json.loads(raw.decode("utf-8"))


def read_chunk(opener, base_url, backend, va, length, timeout, pid):
    q = urllib.parse.urlencode(
        {"va": "0x%x" % va, "len": length, "backend": backend, "pid": pid}
    )
    res = http_json(opener, "%s/api/read?%s" % (base_url, q), timeout)
    if not res.get("ok"):
        if res.get("error") == "target pid changed":
            sys.exit("target process changed during dump")
        return None, res.get("error", "unknown error")
    return bytes.fromhex(res["hex"]), None


def main():
    ap = argparse.ArgumentParser(description=__doc__
                                 or "Dump game memory via GhostPatch")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=7422)
    ap.add_argument("--scheme", default="http")
    ap.add_argument("--base", default=None,
                    help="start VA (default: running game's base from /api/status)")
    ap.add_argument("--size", default=None,
                    help="bytes to dump (default: running game's size)")
    ap.add_argument("--out", required=True, help="output file")
    ap.add_argument("--backend", default="mdbg")
    ap.add_argument("--timeout", type=float, default=30.0)
    ap.add_argument("--chunk", default=hex(CHUNK))
    args = ap.parse_args()

    base_url = "%s://%s:%d" % (args.scheme, args.host, args.port)
    opener = make_opener()
    chunk = parse_int(args.chunk)
    if chunk <= 0 or chunk > CHUNK:
        chunk = CHUNK

    st = http_json(opener, base_url + "/api/status", args.timeout)
    if not st.get("ok"):
        sys.exit("payload /api/status failed: %r" % (st,))
    print("payload %s fw=%s gpu=%s dmap=%s" % (
        st.get("version"), st.get("firmware"), st.get("gpu"), st.get("dmap")))
    g = st.get("game") or {}
    if not g.get("running"):
        sys.exit("no game running: %s" % g.get("error", "?"))

    pid = g.get("pid")
    if pid is None:
        sys.exit("target pid missing from /api/status")
    base = parse_int(args.base) if args.base else parse_int(g["base"])
    size = parse_int(args.size) if args.size else parse_int(g["size"])
    print("target pid=%s title=%s ver=%s base=0x%x size=0x%x" % (
        pid, g.get("titleId"), g.get("version"), base, size))

    img = bytearray(size)
    holes = []
    t0 = time.time()
    off = 0
    nreq = 0
    while off < size:
        n = min(chunk, size - off)
        data, err = read_chunk(opener, base_url, args.backend, base + off, n,
                               args.timeout, pid)
        nreq += 1
        if data is not None and len(data) == n:
            img[off:off + n] = data
        else:
            # Retry in absolute-page-aligned slices; record slices that are
            # genuinely unmapped without discarding readable partial pages.
            print("  chunk 0x%x failed (%s); retrying page by page" % (
                base + off, err))
            cur = base + off
            chunk_end = cur + n
            while cur < chunk_end:
                page_end = (cur & ~(PAGE - 1)) + PAGE
                m = min(page_end, chunk_end) - cur
                d, e = read_chunk(opener, base_url, args.backend,
                                  cur, m, args.timeout, pid)
                nreq += 1
                cur_off = cur - base
                if d is not None and len(d) == m:
                    img[cur_off:cur_off + m] = d
                else:
                    holes.append((cur, m, e))
                cur += m
        off += n
        if (off // chunk) % 64 == 0 or off >= size:
            dt = time.time() - t0
            print("  %6.2f%%  0x%x / 0x%x  (%.1fs)" % (
                100.0 * off / size, off, size, dt))
    dt = time.time() - t0
    with open(args.out, "wb") as f:
        f.write(img)
    meta = {
        "source": base_url,
        "pid": pid,
        "titleId": g.get("titleId"),
        "version": g.get("version"),
        "exe": g.get("exe"),
        "base": "0x%x" % base,
        "size": "0x%x" % size,
        "backend": args.backend,
        "requests": nreq,
        "seconds": round(dt, 2),
        "holes": [{"va": "0x%x" % a, "len": l, "error": e}
                  for (a, l, e) in holes],
    }
    with open(args.out + ".json", "w", encoding="utf-8") as f:
        json.dump(meta, f, indent=2)
    print("wrote %s (%d bytes, %d requests, %.1fs)" % (
        args.out, len(img), nreq, dt))
    if holes:
        print("WARNING: %d unmapped/failed pages zero-filled" % len(holes))
        for a, l, e in holes[:10]:
            print("  0x%x len=0x%x: %s" % (a, l, e))
    else:
        print("no holes: full module image read")


if __name__ == "__main__":
    main()
