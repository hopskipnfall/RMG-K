"""KRC0/KRC1 .krec reader and writer (see Source/n02/n02_client.h and
Source/RMG/Utilities/KailleraExport/KrecParser.cpp). Returns/accepts per-record
controller words in the joybus layout rr_input.c expects."""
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
            if t == 0x19:
                extra.setdefault(t, []).append((len(recs), d[pos:pos + ln]))
            else:
                extra[t] = d[pos:pos + ln]
            pos += ln
        else:
            break
    return {"nplayers": nplayers, "records": recs, "delay_frames": delay,
            "extra": extra, "local_player": pnum,
            "names": [d[272 + i * 32:272 + i * 32 + 32].split(b"\0")[0] for i in range(4)]
            if magic == b"KRC1" else []}


def _fixed(text, size):
    b = text.encode("utf-8")[:size]
    return b + b"\x00" * (size - len(b))


def write(path, game_name, records, nplayers=2, names=("P1", "P2", "", ""),
          save_data=None, timestamp=1765300000, app_name="RMG-K"):
    """Write a KRC1 .krec readable by RMG-K --export-krec and krec.load().

    records: sequence of per-frame lists/tuples of `nplayers` joybus uint32 words
             ((buttons << 16) | ((stickX & 0xFF) << 8) | (stickY & 0xFF)).
    save_data: optional serialized CoreNetplaySaveData payload (0x16 record).
    """
    out = bytearray()
    out += b"KRC1"
    out += _fixed(app_name, 128)
    out += _fixed(game_name, 128)
    out += struct.pack("<IiI", timestamp, 1, nplayers)
    for i in range(4):
        nm = names[i] if i < len(names) else ""
        out += _fixed(nm, 32)
    assert len(out) == 400
    if save_data:
        out += b"\x16" + struct.pack("<I", len(save_data)) + save_data
    rec_hdr = b"\x12" + struct.pack("<H", nplayers * 4)
    fmt = "<%dI" % nplayers
    st = struct.Struct(fmt)
    for row in records:
        out += rec_hdr
        out += st.pack(*(row[i] & 0xFFFFFFFF for i in range(nplayers)))
    with open(path, "wb") as f:
        f.write(out)
