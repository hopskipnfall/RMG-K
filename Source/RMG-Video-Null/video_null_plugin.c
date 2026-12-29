// No-op mupen64plus video plugin. Draws nothing, so it needs no display,
// OpenGL or Vulkan. Used by the headless .rmgr replay export, which only
// needs the game's logic to run.
//
// mupen64plus-core's built-in dummy video can't stand in for this: the game
// waits for the RDP to finish a command list (the DP interrupt), and only a
// plugin that was handed the RDP registers (via InitiateGFX) can mark the
// list as consumed and raise it.
#define M64P_PLUGIN_PROTOTYPES 1
#include "m64p_types.h"
#include "m64p_plugin.h"
#include <stddef.h>

#if defined(_WIN32)
#define VIDEO_EXPORT __declspec(dllexport)
#else
#define VIDEO_EXPORT __attribute__((visibility("default")))
#endif

static GFX_INFO l_GfxInfo;

VIDEO_EXPORT m64p_error CALL PluginStartup(m64p_dynlib_handle handle, void* context, void (*debugCallback)(void*, int, const char*))
{
    return M64ERR_SUCCESS;
}

VIDEO_EXPORT m64p_error CALL PluginShutdown(void)
{
    return M64ERR_SUCCESS;
}

VIDEO_EXPORT m64p_error CALL PluginGetVersion(m64p_plugin_type* type, int* version, int* apiVersion, const char** name, int* capabilities)
{
    if (type != NULL) *type = M64PLUGIN_GFX;
    if (version != NULL) *version = 0x010000;
    if (apiVersion != NULL) *apiVersion = 0x020200;
    if (name != NULL) *name = "RMG-Video-Null";
    if (capabilities != NULL) *capabilities = 0;
    return M64ERR_SUCCESS;
}

VIDEO_EXPORT void CALL ChangeWindow(void) {}
VIDEO_EXPORT int CALL InitiateGFX(GFX_INFO info) { l_GfxInfo = info; return 1; }
VIDEO_EXPORT void CALL MoveScreen(int x, int y) {}
// A real video plugin ends each frame's RDP work with a "full sync", which
// raises the DP interrupt. The game waits for it, so raise it here too.
#define MI_INTR_DP 0x20

VIDEO_EXPORT void CALL ProcessDList(void)
{
    *l_GfxInfo.MI_INTR_REG |= MI_INTR_DP;
    l_GfxInfo.CheckInterrupts();
}
VIDEO_EXPORT void CALL ProcessRDPList(void)
{
    // the "RDP" consumed the whole list; mupen64plus-core schedules the
    // interrupt itself for RDP lists once the flag is set
    *l_GfxInfo.DPC_START_REG = *l_GfxInfo.DPC_CURRENT_REG = *l_GfxInfo.DPC_END_REG;
    *l_GfxInfo.MI_INTR_REG |= MI_INTR_DP;
}
VIDEO_EXPORT void CALL RomClosed(void) {}
VIDEO_EXPORT int CALL RomOpen(void) { return 1; }
VIDEO_EXPORT void CALL ShowCFB(void) {}
VIDEO_EXPORT void CALL UpdateScreen(void) {}
VIDEO_EXPORT void CALL ViStatusChanged(void) {}
VIDEO_EXPORT void CALL ViWidthChanged(void) {}
VIDEO_EXPORT void CALL ReadScreen2(void* dest, int* width, int* height, int front)
{
    if (width != NULL) *width = 0;
    if (height != NULL) *height = 0;
}
VIDEO_EXPORT void CALL SetRenderingCallback(void (*callback)(int)) {}
VIDEO_EXPORT void CALL ResizeVideoOutput(int width, int height) {}
VIDEO_EXPORT void CALL FBRead(unsigned int addr) {}
VIDEO_EXPORT void CALL FBWrite(unsigned int addr, unsigned int size) {}
VIDEO_EXPORT void CALL FBGetFrameBufferInfo(void* pinfo) {}
