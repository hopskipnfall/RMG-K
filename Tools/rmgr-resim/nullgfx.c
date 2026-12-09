// No-op mupen64plus video plugin, for running game logic headless.
#define M64P_PLUGIN_PROTOTYPES 1
#include "m64p_types.h"
#include "m64p_plugin.h"
#include <stddef.h>
#define EXPORT __attribute__((visibility("default")))
static GFX_INFO g;
EXPORT m64p_error PluginStartup(m64p_dynlib_handle h, void* c, void (*d)(void*, int, const char*)) { return M64ERR_SUCCESS; }
EXPORT m64p_error PluginShutdown(void) { return M64ERR_SUCCESS; }
EXPORT m64p_error PluginGetVersion(m64p_plugin_type* t, int* v, int* a, const char** n, int* c)
{ if (t) *t = M64PLUGIN_GFX; if (v) *v = 0x020000; if (a) *a = 0x020200; if (n) *n = "null gfx"; if (c) *c = 0; return M64ERR_SUCCESS; }
EXPORT void ChangeWindow(void) {}
EXPORT int InitiateGFX(GFX_INFO info) { g = info; return 1; }
EXPORT void MoveScreen(int x, int y) {}
EXPORT void ProcessDList(void) { *g.MI_INTR_REG |= 0x20; g.CheckInterrupts(); } /* full sync -> DP interrupt, once per graphics task */
EXPORT void ProcessRDPList(void) { *g.DPC_START_REG = *g.DPC_CURRENT_REG = *g.DPC_END_REG; }
EXPORT void RomClosed(void) {}
EXPORT int RomOpen(void) { return 1; }
EXPORT void ShowCFB(void) {}
EXPORT void UpdateScreen(void) {}
EXPORT void ViStatusChanged(void) {}
EXPORT void ViWidthChanged(void) {}
EXPORT void ReadScreen2(void* d, int* w, int* h, int f) { if (w) *w = 0; if (h) *h = 0; }
EXPORT void SetRenderingCallback(void (*cb)(int)) {}
EXPORT void ResizeVideoOutput(int w, int h) {}
EXPORT void FBRead(unsigned int a) {}
EXPORT void FBWrite(unsigned int a, unsigned int s) {}
EXPORT void FBGetFrameBufferInfo(void* p) {}
