"""KRC0/KRC1 .krec reader (see Source/n02/n02_client.h and
Source/RMG/Utilities/KailleraExport/KrecParser.cpp). Returns the per-record
controller words in the layout rr_input.c expects."""
import struct


def load(path):
    d = open(path, "rb").read()
    magic = d[:4]
    assert magic in (b"KRC0", b"KRC1"), magic
    hdr = 400 if magic == b"KRC1" else 272
    ts, pnum, nplayers = struct.unpack_from("<IiI", d, 260)
    nplayers = max(1, min(4, nplayers))
    bpf = nplayers * 4
    pos = hdr
    recs = []        # per record: list of nplayers words
    extra = {}
    cheats = []
    delay = 0
    in_delay = True
    while pos + 1 < len(d):
        t = d[pos]
        pos += 1
        if t == 0x12:
            (ln,) = struct.unpack_from("<H", d, pos)
            pos += 2
            if ln > 0:
                chunk = d[pos:pos + ln]
                pos += ln
                in_delay = False
            else:
                chunk = bytes(bpf)
                if in_delay:
                    delay += 1
            # a record normally holds exactly bpf bytes; RMG-K reads bpf bytes
            # per record (a longer record would desync its own player), so
            # assert it
            assert len(chunk) == bpf, (len(chunk), bpf)
            words = []
            for i in range(nplayers):
                s = chunk[i * 4:i * 4 + 4]
                # bytes are stored (stickY, stickX, btnLo, btnHi); joybus order
                # is btnHi, btnLo, stickX, stickY
                words.append((s[3] << 24) | (s[2] << 16) | (s[1] << 8) | s[0])
            recs.append(words)
        elif t == 0x14:
            end = d.index(b"\0", pos)
            pos = end + 1 + 4
        elif t == 0x08:
            e1 = d.index(b"\0", pos)
            e2 = d.index(b"\0", e1 + 1)
            pos = e2 + 1
        elif t in (0x16, 0x17, 0x18, 0x19):
            (ln,) = struct.unpack_from("<I", d, pos)
            pos += 4
            extra[t] = d[pos:pos + ln]
            if t == 0x19:
                cheats.append((len(recs), parse_cheats(d[pos:pos + ln])))
            pos += ln
        else:
            break
    game_name = d[132:260].split(b"\0", 1)[0].decode("utf-8", "replace")
    rom_settings = None
    if 0x18 in extra and extra[0x18][:8] == b"RMGKROM1" and len(extra[0x18]) >= 20:
        save_type, dis_extra, tpak, cpo, sidma = struct.unpack_from("<HBBII", extra[0x18], 8)
        rom_settings = {
            "save_type": save_type, "disable_extra_mem": bool(dis_extra),
            "transfer_pak": bool(tpak), "count_per_op": cpo, "si_dma_duration": sidma,
        }
    return {"cheats": cheats, "nplayers": nplayers, "records": recs, "delay_frames": delay,
            "extra": extra, "rom_settings": rom_settings, "local_player": pnum,
            "timestamp": ts, "game_name": game_name,
            "names": [d[272 + i * 32:272 + i * 32 + 32].split(b"\0")[0] for i in range(4)]
            if magic == b"KRC1" else []}


def parse_cheats(p):
    assert p[:8] == b"RMGKCHT1", p[:8]
    pos = 8
    def u32():
        nonlocal pos
        v = struct.unpack_from("<I", p, pos)[0]; pos += 4; return v
    def s32():
        nonlocal pos
        v = struct.unpack_from("<i", p, pos)[0]; pos += 4; return v
    def string():
        nonlocal pos
        n = u32(); v = p[pos:pos + n]; pos += n; return v.decode()
    out = []
    for _ in range(u32()):
        name = string(); string(); string()
        has_opt = p[pos]; pos += 1
        assert not has_opt
        u32()
        codes = []
        for _ in range(u32()):
            addr = u32(); val = s32(); pos += 1 + 4 + 4
            codes.append((addr, val))
        out.append((name, codes))
    return out
