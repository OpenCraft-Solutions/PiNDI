/* Loading the NDI library. */
#include "ndi_lib.h"
#include "device.h"
#include "hwdec.h"

#include <dlfcn.h>

/* ------------------------------------------------------------------ main */

bool load_ndi(void)
{
    /* libndi is large; it is loaded only after the splash so it doesn't delay it. */
    /* The NDI Advanced SDK's library is libndi_advanced.so.6 (its soname). */
    void *lib = dlopen(NDILIB_LIBRARY_NAME, RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        lib = dlopen("libndi_advanced.so.6", RTLD_NOW | RTLD_LOCAL);
    const NDIlib_v6 *(*ndi_load)(void) = lib ? (const NDIlib_v6 *(*)(void))dlsym(lib, "NDIlib_v6_load") : NULL;
    ndi = ndi_load ? ndi_load() : NULL;
    if (!ndi) {
        LOG("ndi: cannot load %s: %s - splash only", NDILIB_LIBRARY_NAME, lib ? "no NDIlib_v6_load" : dlerror());
        return false;
    }
    if (!ndi->initialize()) {
        LOG("ndi: NDIlib_initialize failed (unsupported CPU?) - splash only");
        return false;
    }
    /* The standard SDK decodes only Full NDI (SpeedHQ); NDI|HX needs libndihx.so, which it does not
       ship. Without it, software senders fall back to SpeedHQ and HX-only cameras show no picture.
       The Advanced SDK decodes HX with FFmpeg's libavcodec.so.61 instead. */
    void *hx = dlopen("libndihx.so", RTLD_LAZY | RTLD_LOCAL);
    void *adv = hx ? NULL : dlopen("libndi_advanced.so.6", RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    if (adv) {
        dlclose(adv);
        hx = dlopen("libavcodec.so.61", RTLD_LAZY | RTLD_LOCAL);
    }
    if (hx)
        dlclose(hx);
    hx_decode = hx != NULL;
    if (hx_decode)
        ndi_request_keyframe = (void (*)(NDIlib_recv_instance_t))dlsym(lib, "NDIlib_recv_request_keyframe");
    hwdec_find(); /* for NDI|HX and H.264 RTP */
    char buf[256];
    snprintf(buf, sizeof buf, "version=%s\nhx_receive=%d\n", ndi->version ? ndi->version() : "", hx != NULL);
    write_file_atomic(RUN_DIR "/ndi", buf);
    LOG("ndi: %s, NDI|HX decoding %s", ndi->version ? ndi->version() : "?", hx ? "available" : "not available");
    return true;
}
