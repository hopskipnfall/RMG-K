"""ctypes driver for libmupen64plus.so with a no-op video plugin, the RSP-HLE
plugin, the core's dummy audio, and rr_input.so (input plugin + PIF callback).

One Emu instance per process (the core is a singleton).
"""
import ctypes as C
import os
import sys

M64ERR_SUCCESS = 0
M64TYPE_INT, M64TYPE_FLOAT, M64TYPE_BOOL, M64TYPE_STRING = 1, 2, 3, 4
M64CMD_ROM_OPEN, M64CMD_ROM_CLOSE, M64CMD_EXECUTE, M64CMD_STOP = 1, 2, 5, 6
M64CMD_CORE_STATE_SET = 17
M64CMD_SET_FRAME_CALLBACK = 15
M64CMD_STATE_SAVE, M64CMD_STATE_LOAD = 11, 10
M64PLUGIN_RSP, M64PLUGIN_GFX, M64PLUGIN_AUDIO, M64PLUGIN_INPUT = 1, 2, 3, 4
M64CORE_SPEED_LIMITER = 5
M64P_DBG_PTR_RDRAM = 1

DEBUGCB = C.CFUNCTYPE(None, C.c_void_p, C.c_int, C.c_char_p)
STATECB = C.CFUNCTYPE(None, C.c_void_p, C.c_int, C.c_int)
FRAMECB = C.CFUNCTYPE(None, C.c_uint)


class Emu:
    def __init__(self, core_so, data_dir, cfg_dir, rom_path, gfx_so, rsp_so,
                 input_so, core_cfg, verbose=False, nplayers=2):
        self.verbose = verbose
        self.core_path = core_so
        self.core = C.CDLL(core_so, mode=os.RTLD_NOW | os.RTLD_GLOBAL)
        c = self.core
        c.CoreStartup.argtypes = [C.c_int, C.c_char_p, C.c_char_p, C.c_void_p,
                                  DEBUGCB, C.c_void_p, STATECB]
        c.CoreDoCommand.argtypes = [C.c_int, C.c_int, C.c_void_p]
        c.ConfigOpenSection.argtypes = [C.c_char_p, C.POINTER(C.c_void_p)]
        c.ConfigSetParameter.argtypes = [C.c_void_p, C.c_char_p, C.c_int, C.c_void_p]
        c.CoreAttachPlugin.argtypes = [C.c_int, C.c_void_p]
        c.DebugMemGetPointer.restype = C.c_void_p
        c.DebugMemGetPointer.argtypes = [C.c_int]
        self._dbg = DEBUGCB(self._debug)
        self._st = STATECB(lambda ctx, p, v: None)
        os.makedirs(cfg_dir, exist_ok=True)
        r = c.CoreStartup(0x020001, cfg_dir.encode(), data_dir.encode(), None,
                          self._dbg, None, self._st)
        assert r == 0, "CoreStartup %d" % r
        h = C.c_void_p()
        c.ConfigOpenSection(b"Core", C.byref(h))
        for k, v in core_cfg.items():
            self._set(h, k, v)
        with open(rom_path, "rb") as f:
            rom = f.read()
        self._rom = C.create_string_buffer(rom, len(rom))
        r = c.CoreDoCommand(M64CMD_ROM_OPEN, len(rom), C.cast(self._rom, C.c_void_p))
        assert r == 0, "ROM_OPEN %d" % r
        self.plugins = []
        for typ, path in ((M64PLUGIN_GFX, gfx_so), (M64PLUGIN_RSP, rsp_so),
                          (M64PLUGIN_INPUT, input_so)):
            lib = C.CDLL(path, mode=os.RTLD_NOW | os.RTLD_LOCAL)
            lib.PluginStartup.argtypes = [C.c_void_p, C.c_void_p, DEBUGCB]
            if typ == M64PLUGIN_INPUT:
                C.c_int.in_dll(lib, 'rr_nplayers').value = nplayers
            r = lib.PluginStartup(self._core_handle(), None, self._dbg)
            assert r == 0, "PluginStartup %s %d" % (path, r)
            r = c.CoreAttachPlugin(typ, C.c_void_p(lib._handle))
            assert r == 0, "CoreAttachPlugin %s %d" % (path, r)
            self.plugins.append(lib)
        self.rr = self.plugins[2]
        self.rr.rr_pif_cb  # exists
        c.set_pif_sync_callback.argtypes = [C.c_void_p]
        c.set_pif_sync_callback(C.cast(self.rr.rr_pif_cb, C.c_void_p))
        self._framecb = None
        self.rdram = None

    def _core_handle(self):
        return C.c_void_p(self.core._handle)

    def _debug(self, ctx, level, msg):
        if self.verbose or level <= 1:
            print("[m64p %d] %s" % (level, msg.decode(errors="replace")), flush=True)

    def _set(self, h, k, v):
        if isinstance(v, bool):
            x = C.c_int(int(v)); t = M64TYPE_BOOL
        elif isinstance(v, int):
            x = C.c_int(v); t = M64TYPE_INT
        else:
            x = C.c_char_p(v.encode()); t = M64TYPE_STRING
            self.core.ConfigSetParameter(h, k.encode(), t, x)
            return
        r = self.core.ConfigSetParameter(h, k.encode(), t, C.byref(x))
        assert r == 0, "ConfigSetParameter %s -> %d" % (k, r)

    def set_frame_callback(self, fn):
        self._framecb = FRAMECB(fn)
        self.core.CoreDoCommand(M64CMD_SET_FRAME_CALLBACK, 0, C.cast(self._framecb, C.c_void_p))

    def rom_settings(self):
        """ROM database settings the core resolved for the loaded ROM."""
        class S(C.Structure):
            _fields_ = [("goodname", C.c_char * 256), ("md5", C.c_char * 33), ("savetype", C.c_ubyte),
                        ("status", C.c_ubyte), ("players", C.c_ubyte), ("rumble", C.c_ubyte),
                        ("transferpak", C.c_ubyte), ("mempak", C.c_ubyte), ("biopak", C.c_ubyte),
                        ("disableextramem", C.c_ubyte), ("countperop", C.c_uint),
                        ("sidmaduration", C.c_uint), ("aidmamodifier", C.c_uint)]
        s = S()
        self.core.CoreDoCommand(4, C.sizeof(s), C.byref(s))  # M64CMD_ROM_GET_SETTINGS
        return {f[0]: getattr(s, f[0]) for f in S._fields_}

    def enable_seed_trace(self, rows, tick, addr=None):
        """Needs a DEBUGGER=1 core and the pure interpreter (--cpu 0). Appends
        (tick(), pc, ra) for every game write to the RNG seed."""
        if addr is None:
            import ssb
            addr = ssb.RNG_SEED & 0x7FFFFF
        class BP(C.Structure):
            _fields_ = [("address", C.c_uint32), ("endaddr", C.c_uint32), ("flags", C.c_uint)]
        c = self.core
        h = C.c_void_p()
        c.ConfigOpenSection(b"Core", C.byref(h))
        self._set(h, "EnableDebugger", True)
        c.DebugGetCPUDataPtr.restype = C.c_void_p
        c.DebugBreakpointCommand.argtypes = [C.c_int, C.c_uint, C.c_void_p]

        def init():
            print("debugger init", flush=True)
            bp = BP(addr, addr + 3, 0x01 | 0x04)  # ENABLED | WRITE
            self._bp = bp
            c.DebugBreakpointCommand(2, 0, C.byref(bp))  # M64P_BKP_CMD_ADD_STRUCT
            c.DebugSetRunState(2)  # RUNNING

        def update(pc):
            regs = c.DebugGetCPUDataPtr(2)  # M64P_CPU_REG_REG: 32 x int64
            ra = C.c_int64.from_address(regs + 31 * 8).value & 0xFFFFFFFF
            rows.append((tick(), pc, ra))
            c.DebugSetRunState(2)

        self._dbg_init = C.CFUNCTYPE(None)(init)
        self._dbg_upd = C.CFUNCTYPE(None, C.c_uint)(update)
        self._dbg_vi = C.CFUNCTYPE(None)(lambda: None)
        r = c.DebugSetCallbacks(self._dbg_init, self._dbg_upd, self._dbg_vi)
        assert r == 0, "DebugSetCallbacks %d" % r

    class _SaveData(C.Structure):
        _fields_ = [("data", C.c_void_p * 3), ("size", C.c_int * 3), ("generation", C.c_uint)]

    @staticmethod
    def swizzle_s8(data):
        """Apply or undo mupen64plus-core's ^ S8 byte swizzle for SRAM/FlashRAM."""
        assert sys.byteorder == "little", "^ 3 S8 swizzle assumes little-endian host"
        n = len(data)
        out = bytearray(n)
        for i in range(n):
            j = i ^ 3
            out[i] = data[j] if j < n else 0
        return bytes(out)

    def get_sram(self):
        """SRAM bytes of the running game (M64CMD_ROLLBACK_GET_SAVE_DATA)."""
        buf = C.create_string_buffer(0x8000)
        sd = self._SaveData()
        sd.data[1] = C.cast(buf, C.c_void_p).value
        sd.size[1] = 0x8000
        r = self.core.CoreDoCommand(45, 0, C.byref(sd))
        assert r == 0, r
        return buf.raw[:sd.size[1]]

    def set_sram(self, data):
        """Start the game from these SRAM bytes (core byte order). Before execute()."""
        self._sram = C.create_string_buffer(bytes(data), len(data))
        sd = self._SaveData()
        sd.data[1] = C.cast(self._sram, C.c_void_p).value
        sd.size[1] = len(data)
        self._sd = sd
        r = self.core.CoreDoCommand(44, 0, C.byref(sd))
        assert r == 0, r

    def set_save_data(self, kinds_cart):
        """Load SaveData (0x0E) kinds (cartridge byte order) before execute().

        EEPROM (kind 0) is already in cartridge order; SRAM (kind 1) and
        FlashRAM (kind 2) re-apply mupen64plus-core's ^ S8 byte swizzle.
        """
        sd = self._SaveData()
        bufs = []
        any_loaded = False
        for kind in (0, 1, 2):
            raw = kinds_cart.get(kind)
            if not raw:
                continue
            core_bytes = bytes(raw) if kind == 0 else self.swizzle_s8(raw)
            buf = C.create_string_buffer(core_bytes, len(core_bytes))
            bufs.append(buf)
            sd.data[kind] = C.cast(buf, C.c_void_p).value
            sd.size[kind] = len(core_bytes)
            any_loaded = True
        if not any_loaded:
            return
        self._save_bufs = bufs
        self._sd = sd
        r = self.core.CoreDoCommand(44, 0, C.byref(sd))
        assert r == 0, r

    def map_rdram(self):
        p = self.core.DebugMemGetPointer(M64P_DBG_PTR_RDRAM)
        self.rdram = (C.c_uint32 * (0x800000 // 4)).from_address(p)
        return self.rdram

    def unlimited_speed(self):
        v = C.c_int(0)
        self.core.CoreDoCommand(M64CMD_CORE_STATE_SET, M64CORE_SPEED_LIMITER, C.byref(v))

    def execute(self):
        return self.core.CoreDoCommand(M64CMD_EXECUTE, 0, None)

    def stop(self):
        self.core.CoreDoCommand(M64CMD_STOP, 0, None)
