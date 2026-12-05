#!/usr/bin/env python3
"""
End-to-end protocol, ivshmem SPSC ring, Metal GPU Host, and Wayland Compositor
smoke test against the real macOS virland-host binary.

Verifies both:
  - Milestone 1: wl_shm zero-copy Direct Buffer Pool -> Metal presentation
  - Milestone 2: ivshmem GPU Command Ring (CREATE_RESOURCE + RENDER_TEST_PATTERN)
                 + MTLEvent fence completion + zwp_linux_dmabuf_v1 presentation
"""
import mmap
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

VGPU_SHM_MAGIC = 0x5647505553484D31
VGPU_SHM_VERSION = 1
VGPU_SHM_SIZE = 256 * 1024 * 1024
VGPU_SHM_CMD_RING_OFFSET = 0x00004000
VGPU_SHM_CMD_RING_SIZE = 0x00400000
VGPU_SHM_CMD_RING_CAPACITY = 65536
VGPU_SHM_POOL_OFFSET = 0x00404000
VGPU_SHM_POOL_SIZE = VGPU_SHM_SIZE - VGPU_SHM_POOL_OFFSET

VGPU_CTRL_MAGIC = 0x56474D53
MSG_HELLO = 1
MSG_GPU_DOORBELL = 2
MSG_GPU_FENCE_COMPLETE = 3
MSG_WAYLAND_WIRE = 4
MSG_CLIENT_CONNECT = 5
MSG_CLIENT_DISCONNECT = 6

CMD_CREATE_RESOURCE = 1
CMD_DESTROY_RESOURCE = 2
CMD_RENDER_TEST_PATTERN = 3

OOB_SHM_DIRECT_REF = 1
OOB_DMABUF_HOST_REF = 2
OOB_INLINE_BLOB = 3

FORMAT_XRGB8888 = 0x34325258


def wl_str(s: str) -> bytes:
    b = s.encode("utf-8") + b"\x00"
    pad = (4 - (len(b) & 3)) & 3
    return struct.pack("<I", len(b)) + b + (b"\x00" * pad)


def wl_msg(obj_id: int, opcode: int, body: bytes = b"") -> bytes:
    size = 8 + len(body)
    return struct.pack("<II", obj_id, (size << 16) | opcode) + body


def pack_wire_pkt(wire: bytes, oobs: list[tuple[int, bytes]] = ()) -> bytes:
    out = struct.pack("<II", len(wire), len(oobs)) + wire
    for otype, opayload in oobs:
        out += struct.pack("<II", otype, len(opayload)) + opayload
    return out


def send_frame(sock: socket.socket, mtype: int, client_id: int, payload: bytes = b""):
    hdr = struct.pack("<IIII", VGPU_CTRL_MAGIC, mtype, client_id, len(payload))
    sock.sendall(hdr + payload)


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("EOF on control socket")
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock: socket.socket):
    hdr = recv_exact(sock, 16)
    magic, mtype, cid, length = struct.unpack("<IIII", hdr)
    assert magic == VGPU_CTRL_MAGIC, f"Bad magic: {hex(magic)}"
    payload = recv_exact(sock, length) if length else b""
    return mtype, cid, payload


def parse_wire_events(payload: bytes):
    wire_len, oob_count = struct.unpack_from("<II", payload, 0)
    wire = payload[8 : 8 + wire_len]
    oobs = []
    pos = 8 + wire_len
    for _ in range(oob_count):
        otype, olen = struct.unpack_from("<II", payload, pos)
        pos += 8
        oobs.append((otype, payload[pos : pos + olen]))
        pos += olen
    events = []
    off = 0
    while off + 8 <= len(wire):
        oid, sz_op = struct.unpack_from("<II", wire, off)
        op = sz_op & 0xFFFF
        sz = sz_op >> 16
        events.append((oid, op, wire[off + 8 : off + sz]))
        off += sz
    return events, oobs


def init_shm_header(mm: mmap.mmap):
    mm[0:4096] = b"\x00" * 4096
    struct.pack_into(
        "<QIIQQQIIQQ",
        mm,
        0,
        VGPU_SHM_MAGIC,
        VGPU_SHM_VERSION,
        1,  # GUEST_READY
        VGPU_SHM_SIZE,
        VGPU_SHM_CMD_RING_OFFSET,
        VGPU_SHM_CMD_RING_SIZE,
        VGPU_SHM_CMD_RING_CAPACITY,
        64,
        VGPU_SHM_POOL_OFFSET,
        VGPU_SHM_POOL_SIZE,
    )


def push_gpu_cmd(mm: mmap.mmap, opcode: int, flags: int, fence_id: int, res_id: int, p0=0, p1=0, p2=0, p3=0):
    head = struct.unpack_from("<Q", mm, 0x40)[0]
    slot_off = VGPU_SHM_CMD_RING_OFFSET + (head & (VGPU_SHM_CMD_RING_CAPACITY - 1)) * 64
    struct.pack_into("<IIQQIIII", mm, slot_off, opcode, flags, fence_id, res_id, p0, p1, p2, p3)
    struct.pack_into("<Q", mm, 0x40, head + 1)
    if fence_id:
        struct.pack_into("<Q", mm, 0xC8, fence_id)
    return head + 1


def main():
    repo = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
    host_bin = os.path.join(repo, "host", ".build", "release", "virland-host")
    if not os.path.exists(host_bin):
        host_bin = os.path.join(repo, "host", ".build", "debug", "virland-host")
    assert os.path.exists(host_bin), f"virland-host binary not found at {host_bin}"

    with tempfile.TemporaryDirectory(prefix="vgpu_smoke_") as tmp:
        shm_path = os.path.join(tmp, "vgpu_shm.bin")
        sock_path = os.path.join(tmp, "vgpu_ctrl.sock")

        with open(shm_path, "wb") as f:
            f.truncate(VGPU_SHM_SIZE)

        fd = os.open(shm_path, os.O_RDWR)
        mm = mmap.mmap(fd, VGPU_SHM_SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        init_shm_header(mm)

        proc = subprocess.Popen(
            [host_bin, "--shm", shm_path, "--listen-unix", sock_path, "-v"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        try:
            # Wait for unix socket
            for _ in range(50):
                if os.path.exists(sock_path):
                    break
                time.sleep(0.1)
            assert os.path.exists(sock_path), "virland-host did not create unix socket"

            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.settimeout(5.0)
            sock.connect(sock_path)

            # 1. HELLO
            send_frame(sock, MSG_HELLO, 0, struct.pack("<IIQ", VGPU_SHM_VERSION, 0, VGPU_SHM_SIZE))
            mtype, cid, payload = recv_frame(sock)
            assert mtype == MSG_HELLO, f"Expected HELLO, got {mtype}"
            print("[PASS] HELLO handshake")

            # 2. Client connect + registry + binds
            cid = 1
            send_frame(sock, MSG_CLIENT_CONNECT, cid)
            wire = wl_msg(1, 1, struct.pack("<I", 2))  # wl_display.get_registry(id=2)
            wire += wl_msg(1, 0, struct.pack("<I", 3))  # wl_display.sync(id=3)
            send_frame(sock, MSG_WAYLAND_WIRE, cid, pack_wire_pkt(wire))

            globals_seen = {}
            got_sync = False
            while not got_sync:
                mtype, _, pl = recv_frame(sock)
                if mtype != MSG_WAYLAND_WIRE:
                    continue
                evs, _ = parse_wire_events(pl)
                for oid, op, body in evs:
                    if oid == 2 and op == 0:
                        name, slen = struct.unpack_from("<II", body, 0)
                        iface = body[8 : 8 + slen - 1].decode()
                        globals_seen[iface] = name
                    elif oid == 3 and op == 0:
                        got_sync = True

            for req in ("wl_compositor", "wl_shm", "xdg_wm_base", "zwp_linux_dmabuf_v1", "wl_seat"):
                assert req in globals_seen, f"Missing global {req}: {globals_seen}"
            print(f"[PASS] Wayland globals advertised: {sorted(globals_seen.keys())}")

            # Bind globals: compositor=10, shm=11, xdg_wm_base=12, dmabuf=13, seat=14
            wire = b""
            for iface, ver, new_id in [
                ("wl_compositor", 4, 10),
                ("wl_shm", 1, 11),
                ("xdg_wm_base", 2, 12),
                ("zwp_linux_dmabuf_v1", 3, 13),
                ("wl_seat", 5, 14),
            ]:
                wire += wl_msg(2, 0, struct.pack("<I", globals_seen[iface]) + wl_str(iface) + struct.pack("<II", ver, new_id))
            # wl_seat.get_keyboard(id=15) -> exercises OOB_INLINE_BLOB keymap
            wire += wl_msg(14, 1, struct.pack("<I", 15))
            # Create surface(20), xdg_surface(21), xdg_toplevel(22), initial commit
            wire += wl_msg(10, 0, struct.pack("<I", 20))
            wire += wl_msg(12, 2, struct.pack("<II", 21, 20))
            wire += wl_msg(21, 1, struct.pack("<I", 22))
            wire += wl_msg(22, 2, wl_str("virland-host Smoke Test"))
            wire += wl_msg(20, 6)  # wl_surface.commit (initial)
            send_frame(sock, MSG_WAYLAND_WIRE, cid, pack_wire_pkt(wire))

            got_keymap_blob = False
            got_xdg_configure = False
            while not (got_keymap_blob and got_xdg_configure):
                mtype, _, pl = recv_frame(sock)
                if mtype != MSG_WAYLAND_WIRE:
                    continue
                evs, oobs = parse_wire_events(pl)
                for otype, odata in oobs:
                    if otype == OOB_INLINE_BLOB:
                        bsz = struct.unpack_from("<I", odata, 0)[0]
                        assert bsz > 100 and b"xkb_keymap" in odata[8 : 8 + bsz]
                        got_keymap_blob = True
                for oid, op, body in evs:
                    if oid == 21 and op == 0:
                        got_xdg_configure = True
            print("[PASS] wl_keyboard.keymap (OOB_INLINE_BLOB) + xdg_surface.configure")

            # 3. Milestone 1: wl_shm zero-copy Direct Buffer Pool -> Metal presentation
            w, h = 256, 256
            stride = w * 4
            buf_bytes = stride * h
            shm_off = VGPU_SHM_POOL_OFFSET
            mm[shm_off : shm_off + buf_bytes] = (b"\x20\x80\xff\xff" * (w * h))

            oob_shm = struct.pack("<QII", shm_off, buf_bytes, 0)
            send_frame(
                sock,
                MSG_WAYLAND_WIRE,
                cid,
                pack_wire_pkt(wl_msg(11, 0, struct.pack("<Ii", 30, buf_bytes)), [(OOB_SHM_DIRECT_REF, oob_shm)]),
            )
            wire = wl_msg(30, 0, struct.pack("<IiiiiI", 31, 0, w, h, stride, 1))  # create_buffer XRGB8888
            wire += wl_msg(20, 1, struct.pack("<Iii", 31, 0, 0))  # attach
            wire += wl_msg(20, 3, struct.pack("<I", 32))  # frame callback 32
            wire += wl_msg(20, 6)  # commit
            send_frame(sock, MSG_WAYLAND_WIRE, cid, pack_wire_pkt(wire))

            got_shm_release = False
            got_shm_frame = False
            while not (got_shm_release and got_shm_frame):
                mtype, _, pl = recv_frame(sock)
                if mtype != MSG_WAYLAND_WIRE:
                    continue
                evs, _ = parse_wire_events(pl)
                for oid, op, _ in evs:
                    if oid == 31 and op == 0:
                        got_shm_release = True
                    elif oid == 32 and op == 0:
                        got_shm_frame = True
            print("[PASS] Milestone 1: wl_shm zero-copy MTLBuffer -> CAMetalLayer present + release + frame done")

            # 4. Milestone 2: GPU Command Ring + Metal MTLTexture + MTLEvent + zwp_linux_dmabuf_v1
            res_id = 42
            fence_id = 7
            push_gpu_cmd(mm, CMD_CREATE_RESOURCE, 0, 0, res_id, 320, 240, FORMAT_XRGB8888, 0)
            head = push_gpu_cmd(mm, CMD_RENDER_TEST_PATTERN, 1, fence_id, res_id, 0, 0, 320, 240)
            send_frame(sock, MSG_GPU_DOORBELL, 0, struct.pack("<QQ", head, fence_id))

            # Send dmabuf create_params(40), add(OOB_DMABUF_HOST_REF), create_immed(41), attach, commit
            send_frame(sock, MSG_WAYLAND_WIRE, cid, pack_wire_pkt(wl_msg(13, 1, struct.pack("<I", 40))))
            oob_dmabuf = struct.pack("<QIIIIII", res_id, 320, 240, FORMAT_XRGB8888, 320 * 4, 0, 0)
            send_frame(
                sock,
                MSG_WAYLAND_WIRE,
                cid,
                pack_wire_pkt(
                    wl_msg(40, 1, struct.pack("<IIIII", 0, 0, 320 * 4, 0, 0)),
                    [(OOB_DMABUF_HOST_REF, oob_dmabuf)],
                ),
            )
            wire = wl_msg(40, 3, struct.pack("<IiiII", 41, 320, 240, FORMAT_XRGB8888, 0))  # create_immed
            wire += wl_msg(20, 1, struct.pack("<Iii", 41, 0, 0))  # attach dmabuf
            wire += wl_msg(20, 3, struct.pack("<I", 42))  # frame callback 42
            wire += wl_msg(20, 6)  # commit
            send_frame(sock, MSG_WAYLAND_WIRE, cid, pack_wire_pkt(wire))

            got_fence_msg = False
            got_dma_release = False
            got_dma_frame = False
            while not (got_fence_msg and got_dma_release and got_dma_frame):
                mtype, _, pl = recv_frame(sock)
                if mtype == MSG_GPU_FENCE_COMPLETE:
                    fid, rid = struct.unpack("<QQ", pl)
                    assert fid == fence_id and rid == res_id, f"Unexpected fence {fid}/{rid}"
                    got_fence_msg = True
                elif mtype == MSG_WAYLAND_WIRE:
                    evs, _ = parse_wire_events(pl)
                    for oid, op, _ in evs:
                        if oid == 41 and op == 0:
                            got_dma_release = True
                        elif oid == 42 and op == 0:
                            got_dma_frame = True

            tail = struct.unpack_from("<Q", mm, 0x80)[0]
            completed = struct.unpack_from("<Q", mm, 0xC0)[0]
            assert tail == head, f"Ring tail ({tail}) != head ({head})"
            assert completed == fence_id, f"SHM last_completed_fence ({completed}) != {fence_id}"
            print("[PASS] Milestone 2: GPU ring -> MTLTexture -> MTLEvent fence -> zwp_linux_dmabuf_v1 present")

            # Cleanly destroy resource & disconnect
            head = push_gpu_cmd(mm, CMD_DESTROY_RESOURCE, 0, 0, res_id)
            send_frame(sock, MSG_GPU_DOORBELL, 0, struct.pack("<QQ", head, 0))
            send_frame(sock, MSG_CLIENT_DISCONNECT, cid)
            time.sleep(0.15)
            sock.close()
            print("[PASS] All virland-host Milestone 1 & Milestone 2 checks succeeded!")
        finally:
            proc.terminate()
            try:
                _, err = proc.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                _, err = proc.communicate()
            mm.close()
            os.close(fd)
            if err:
                print("--- virland-host stderr ---")
                print(err.decode(errors="replace"))


if __name__ == "__main__":
    main()
