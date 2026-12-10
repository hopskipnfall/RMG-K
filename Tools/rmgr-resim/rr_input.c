/*
 * rr_input.c - input plugin + PIF sync callback for the rmgr-resim harness.
 *
 * Loaded as the mupen64plus *input plugin* (so the core has controllers
 * 0..rr_nplayers-1 "present"), and also provides the PIF sync callback that
 * overwrites the controller replies, mirroring
 * Source/RMG/Utilities/KailleraExport/PifReplay.cpp: one input record is
 * consumed on the first JCMD_CONTROLLER_READ after each frame callback
 * (rr_vi()), and the status/read/pak replies of the driven channels are forced
 * exactly like RMG-K's playback does.
 *
 * Two input sources:
 *   tape mode   (rr_mode=0): a flat array of 32-bit words, rr_nplayers words per record
 *   direct mode (rr_mode=1): rr_direct[0..3], set by the caller at every frame callback
 * A word is (buttons << 16) | (stickX & 0xff) << 8 | (stickY & 0xff), i.e. the
 * 4 bytes of a joybus controller reply read big-endian.
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define M64P_PLUGIN_PROTOTYPES 1
#include "m64p_types.h"
#include "m64p_plugin.h"

#define EXPORT __attribute__((visibility("default")))

struct pif_channel { void* jbd; const void* ijbd; uint8_t* tx; uint8_t* tx_buf; uint8_t* rx; uint8_t* rx_buf; };
struct pif { uint8_t* base; uint8_t* ram; struct pif_channel channels[5]; };

enum { JCMD_STATUS = 0, JCMD_CONTROLLER_READ = 1, JCMD_PAK_READ = 2, JCMD_PAK_WRITE = 3, JCMD_RESET = 0xFF };

EXPORT int rr_mode = 0;
EXPORT int rr_nplayers = 2;          /* channels driven by the callback (also: ports "present") */
EXPORT const uint32_t* rr_tape = NULL;
EXPORT int rr_tape_len = 0;          /* records */
EXPORT int rr_tape_idx = 0;
EXPORT uint32_t rr_direct[4] = {0, 0, 0, 0};
EXPORT uint32_t rr_cur[4] = {0, 0, 0, 0};   /* the record applied at the last consumed poll */
EXPORT int rr_polls = 0;             /* records consumed so far (poll counter) */
EXPORT int rr_finished = 0;
static int s_synced = 0;

EXPORT void rr_vi(void) { s_synced = 0; }

EXPORT void rr_pif_cb(struct pif* p)
{
    if (p == NULL) return;
    int is_read = p->channels[0].tx != NULL && p->channels[0].tx_buf != NULL &&
                  p->channels[0].tx_buf[0] == JCMD_CONTROLLER_READ && p->channels[0].rx_buf != NULL;
    if (is_read && !s_synced)
    {
        s_synced = 1;
        if (rr_mode == 0)
        {
            if (rr_tape_idx < rr_tape_len)
            {
                for (int i = 0; i < 4; i++)
                    rr_cur[i] = (i < rr_nplayers) ? rr_tape[(size_t)rr_tape_idx * rr_nplayers + i] : 0;
                rr_tape_idx++;
            }
            else { rr_finished = 1; memset(rr_cur, 0, sizeof(rr_cur)); }
        }
        else
            memcpy(rr_cur, rr_direct, sizeof(rr_cur));
        rr_polls++;
    }
    for (int i = 0; i < rr_nplayers && i < 4; i++)
    {
        struct pif_channel* c = &p->channels[i];
        if (c->tx == NULL || c->rx == NULL || c->tx_buf == NULL) continue;
        *c->rx &= ~0xC0;
        uint8_t cmd = c->tx_buf[0];
        if (cmd == JCMD_STATUS || cmd == JCMD_RESET)
        {
            if (c->rx_buf) { c->rx_buf[0] = 0x00; c->rx_buf[1] = 0x05; c->rx_buf[2] = 0; }
        }
        else if (cmd == JCMD_CONTROLLER_READ)
        {
            if (c->rx_buf)
            {
                c->rx_buf[0] = (rr_cur[i] >> 24) & 0xFF; c->rx_buf[1] = (rr_cur[i] >> 16) & 0xFF;
                c->rx_buf[2] = (rr_cur[i] >> 8) & 0xFF;  c->rx_buf[3] = rr_cur[i] & 0xFF;
            }
        }
        else if (cmd == JCMD_PAK_READ) { if (c->rx_buf) c->rx_buf[32] = 255; }
        else if (cmd == JCMD_PAK_WRITE) { if (c->rx_buf) c->rx_buf[0] = 255; }
    }
}

/* ---- minimal input plugin ---- */
EXPORT m64p_error PluginStartup(m64p_dynlib_handle h, void* c, void (*d)(void*, int, const char*)) { (void)h; (void)c; (void)d; return M64ERR_SUCCESS; }
EXPORT m64p_error PluginShutdown(void) { return M64ERR_SUCCESS; }
EXPORT m64p_error PluginGetVersion(m64p_plugin_type* t, int* v, int* a, const char** n, int* c)
{ if (t) *t = M64PLUGIN_INPUT; if (v) *v = 0x020000; if (a) *a = 0x020100; if (n) *n = "rr input"; if (c) *c = 0; return M64ERR_SUCCESS; }
EXPORT void InitiateControllers(CONTROL_INFO info)
{
    for (int i = 0; i < 4; i++)
    {
        info.Controls[i].Present = i < rr_nplayers;
        info.Controls[i].RawData = 0;
        info.Controls[i].Plugin = PLUGIN_NONE;
        info.Controls[i].Type = CONT_TYPE_STANDARD;
    }
}
EXPORT void GetKeys(int c, BUTTONS* k) { (void)c; k->Value = 0; }
EXPORT void ControllerCommand(int c, unsigned char* cmd) { (void)c; (void)cmd; }
EXPORT void ReadController(int c, unsigned char* cmd) { (void)c; (void)cmd; }
EXPORT int RomOpen(void) { return 1; }
EXPORT void RomClosed(void) {}
EXPORT void SDL_KeyDown(int m, int k) { (void)m; (void)k; }
EXPORT void SDL_KeyUp(int m, int k) { (void)m; (void)k; }
