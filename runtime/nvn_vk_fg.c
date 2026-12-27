/* [witchtime] issue 119: frame generation. A generated picture is shown between every two frames of the game:
 *   frame N is finished -> the picture between N-1 and N goes to the window at N's tick -> N itself half a frame later.
 * So the window gets two presents a game frame (nvn_vk_draw.c vk_present2 runs its swapchain part twice, the generated
 * picture first; the real frame is kept in g_pend[1] and a timer thread here posts its present to the render thread).
 * The game's own clock and tick do not change; the real frame is on screen half a frame later than without this.
 *
 * frame_generation = on with frame_generator = fsr | dlss (graphics.ini; WT_FRAMEGEN = off | on | fsr | dlss wins, and has
 * test: the real frame twice, to see the pacing).
 * The generators are the PLAYER'S DLLs, as with DLSS and FSR 4 (nothing of AMD's or NVIDIA's is here or in a release):
 *   fsr:  amd_fidelityfx_loader_vk.dll + amd_fidelityfx_framegeneration_vk.dll (AMD FSR SDK 2.4.0), through AMD's MIT
 *         headers (third_party/ffx_api). Only AMD's frame generation context is used, with our own images: NOT its
 *         frame-generation swapchain (four queues and a present thread of its own, against display.c's pacing).
 *   dlss: nvngx_dlss.dll + nvngx_dlssg.dll, through the driver's NGX runtime as nvn_vk_dlss.c does (feature 11). NVIDIA
 *         publishes no interface for this feature outside Streamline: the parameter names are those the open project
 *         dlssg-to-fsr3 (GPL-3.0, Nukem9) reads in NVIDIA's place, plus the camera matrices NVIDIA's own DLL asks for
 *         (its log names what is missing: WT_NGX_LOG=1 in nvn_vk_dlss.c). A GUESS until an RTX 40 owner runs it.
 * Both need what an upscaler mode makes each frame (motion vectors, the jitter, the camera): frame generation runs only
 * in frames where fsr_run ran (upscaler not off, a 3D scene). Menus and movies are presented as before.
 *
 * NOT RUN with either DLL (2026-11-16, written on Linux). The pacing was run with WT_FRAMEGEN=test.
 * From Hotel Luigi, where both ran (RTX 5070 Ti, Intel Arc B390): an sRGB window texture has no storage, so DLSS-G wrote
 * black pictures (fg_make: UNORM views) and AMD's came out linear, far too dark (G.lin, fga_run); AMD's 3.1.6 refuses the
 * setup without its swapchain unless told so (result 3, as in issue 119's logs: fga_prepare), and an Arc driver refused
 * AMD's descriptor pool (fga_pool).
 *
 * THE PICTURE WITHOUT THE HUD (fg_draw): in a frame with a scene the game's first draw into the window texture is its last
 * post pass (FXAA from the tone map's target); the HUD's draws follow into the same texture. Before the second draw the
 * window texture is copied to G.hud. Both generators take it: they work out the in-between picture from it and put the
 * HUD of the real frame on top, so the HUD does not move or smear. A scene frame where no second draw came (no HUD on
 * screen) gives the finished picture as its own HUD-less one. frame_generation_hud = off (WT_FG_HUD=0): not handed over.
 * Not done: HDR output takes the 8-bit picture. */
enum { FG_OFF, FG_FSR, FG_DLSS, FG_TEST };
void nvn_front_post_fg_flush(void);                /* nvn_gl.c */
double display_refresh_hz(void);                   /* display.c */
int display_fg_cap(int hz);                        /* display.c: the game's rate at most hz (0: no cap); returns the rate now */
void display_fg_picture(void);                     /* display.c: one generated picture sent to the window (the overlay) */
static struct {
    FImg out, hud; int w, h; VkFormat fmt;         /* the generated picture, and the frame without its HUD (fg_draw): the window texture's size and format */
    FImg bb; VkImageView out_u, hud_u, bb_u; VkFormat ufmt;      /* an sRGB window texture (no storage): bb its copy, and the UNORM views DLSS frame generation reads and writes (ufmt; 0: none needed) */
    FImg lin;                                      /* an sRGB window texture: AMD's picture in linear values, an image made UNORM, blitted into `out` (fga_run) */
    Tex *win; LONG64 win_frame, hud_frame; int win_draws;      /* the window texture drawn into in F.frame = win_frame, the draws into it so far; hud_frame: G.hud is of that frame */
    int said;                                      /* bit per reason: said once */
    LONG64 scene_frame; int scene_w, scene_h, scene_reset;      /* fsr_run of F.frame = scene_frame left its depth, vectors and camera (fg_scene) */
    float view_to_clip[16], clip_to_view[16], clip_to_prev[16], prev_to_clip[16];      /* [issue 342] NGX DLSS-G matrices (row-vector convention, unjittered) */
    float cam_pos[3], cam_right[3], cam_up[3], cam_fwd[3], cam_near, cam_far, cam_fov, cam_aspect, jitter[2];
    uint64_t id; LONG64 last, runs, shown;         /* id: AMD's frame number; last: F.frame of the last generated picture */
    LONG64 t_prev, half, t_prev_ios;               /* pacing: the last present job, half a game frame (QPC ticks); [witchtime] iOS: the last frame for the late count */
    CRITICAL_SECTION lock; CONDITION_VARIABLE cv; HANDLE thread; LONG64 due; int armed;
} G;
static int fg_mode(void) { return gfx_options()->frame_gen; }
static int fg_hud_on(void) { static int e = -2; if (e == -2) { const char *s = getenv("WT_FG_HUD"); e = s ? atoi(s) != 0 : -1; } return e >= 0 ? e : !gfx_options()->frame_gen_no_hud; }
static void fg_copy(VTex *from, VTex *to) {        /* the whole image; both are left in their transfer layouts */
    VkImageCopy c; memset(&c, 0, sizeof c);
    c.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.srcSubresource.layerCount = 1; c.dstSubresource = c.srcSubresource;
    c.extent.width = (uint32_t)from->w; c.extent.height = (uint32_t)from->h; c.extent.depth = 1;
    pass_end();
    vt_layout(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); vt_layout(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    cmd_begin();
    vkCmdCopyImage(R.cmd, from->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}
/* nvn_vk_draw.c, before every draw (render thread): the window texture without the HUD, see the top */
static void fg_draw(VStage *fs) {
    static int log = -1;
    Tex *c = R.ncol ? R.col[0].tex : NULL;
    if (!gfx_options()->frame_gen || !c || F.ran != F.frame || !wintex_is(c) || c->dead || !c->vk) return;      /* (F.ran: fsr_run ran in this frame, so it has a scene) */
    if (G.win_frame != F.frame || G.win != c) { G.win_frame = F.frame; G.win = c; G.win_draws = 0; }
    if (log < 0) { const char *e = getenv("WT_FG_HUDLOG"); log = e ? atoi(e) : 0; }      /* TEST: the draws into the window texture of that many scene frames */
    if (log > 0 && G.win_draws < 6) { printf("nvn_vk_fg: hudlog: frame %lld, draw %d into the window texture: fragment stage %u (%d samplers)\n", (long long)F.frame, G.win_draws, fs ? fs->id : 0u, fs ? fs->nsmp : 0); if (G.win_draws == 5) log--; }
    if (G.win_draws++ != 1) return;
    VTex *vt = c->vk;
    if (!G.hud.vt || G.w != vt->w || G.h != vt->h || G.fmt != vt->fmt || vt->samples != 1) return;      /* (made by fg_make, for the window texture's size) */
    fg_copy(vt, G.hud.vt);
    G.hud_frame = F.frame;
}
static void fg_say(int bit, const char *why) { if (!(G.said >> bit & 1)) { G.said |= 1 << bit; printf("nvn_vk_fg: no generated picture: %s\n", why); } }
/* the camera of this frame's scene, back from fsr_run's constants: deviceToViewDepth = {-q, q * near, .., tan(fovy / 2)}, q = far / (near - far) */
static void fg_camera(float *zn, float *zf, float *fov) {
    float q = -F.k.deviceToViewDepth[0];
    *zn = q != 0 ? F.k.deviceToViewDepth[1] / q : 0.1f; *zf = 1.0f + q != 0 ? q * *zn / (1.0f + q) : 5000.0f;
    if (!(*zn > 0) || !(*zf > *zn)) { *zn = 0.1f; *zf = 5000.0f; }
    *fov = 2.0f * atanf(F.k.deviceToViewDepth[3]);
}

#ifdef WT_IOS
#define FG_MVONLY 1                                /* [witchtime] iOS: the motion vectors come without an upscaler (nvn_vk_fsr.c fsr_mvonly) */
#else
#define FG_MVONLY 0
#endif
#ifdef _WIN32
#include "third_party/ffx_api/framegeneration/include/ffx_framegeneration.h"
static void fg_blit(VTex *from, VTex *to) {        /* the same size, the formats converted (linear values into sRGB); both left in their transfer layouts */
    VkImageBlit b; memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1; b.dstSubresource = b.srcSubresource;
    b.srcOffsets[1].x = from->w; b.srcOffsets[1].y = from->h; b.srcOffsets[1].z = 1; b.dstOffsets[1] = b.srcOffsets[1];
    pass_end();
    vt_layout(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); vt_layout(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    cmd_begin();
    vkCmdBlitImage(R.cmd, from->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
}
/* ---- fsr: AMD's frame generation context (the loader and fsr4_res are nvn_vk_fsr4.c's) */
static struct {
    int ok;                                        /* 0 not tried, 1 ready, -1 not available (logged once) */
    ffxContext c; struct ffxCreateContextDescFrameGeneration cd; struct ffxCreateContextDescFrameGenerationVersion ver; struct ffxCreateBackendVKDesc vk;
    int dw, dh, rw, rh; VkFormat fmt;              /* what the context was created for */
    LONG64 prep;                                   /* F.frame of the last prepare */
} GA;
static void fga_off(const char *why, unsigned r) {
    if (GA.ok >= 0) { if (r) printf("nvn_vk_fg: FSR frame generation is off: %s (AMD's result %u)\n", why, r); else printf("nvn_vk_fg: FSR frame generation is off: %s\n", why); }
    GA.ok = -1;
}
/* AMD's Vulkan backend asks for descriptor pools of 512 descriptors of every type a set: for frame generation 16000
 * sets, 8 million descriptors of each type, and an Intel Arc driver refuses that much (VK_ERROR_OUT_OF_HOST_MEMORY; the
 * context is not made, AMD's result 3). Its passes take a few dozen a set, so after a refusal the same pool is asked
 * for again with half as many of each type, until the driver makes it. AMD gets this through fga_gdpa. */
static PFN_vkCreateDescriptorPool fga_pool_real;
static VkResult VKAPI_CALL fga_pool(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *al, VkDescriptorPool *o) {
    VkResult r = fga_pool_real(d, ci, al, o);
    if ((r != VK_ERROR_OUT_OF_HOST_MEMORY && r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_FRAGMENTATION) || !ci->poolSizeCount || ci->poolSizeCount > 16) return r;
    VkDescriptorPoolSize s[16]; VkDescriptorPoolCreateInfo c = *ci; uint32_t most;
    memcpy(s, ci->pPoolSizes, ci->poolSizeCount * sizeof *s); c.pPoolSizes = s;
    do {
        most = 0;
        for (uint32_t i = 0; i < c.poolSizeCount; i++) { if (s[i].descriptorCount > 1) s[i].descriptorCount /= 2; if (s[i].descriptorCount > most) most = s[i].descriptorCount; }
        r = fga_pool_real(d, &c, al, o);
    } while ((r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_FRAGMENTATION) && most > c.maxSets);
    printf("nvn_vk_fg: the driver refused AMD's descriptor pool (%u sets, up to %u descriptors of a type); %s with up to %u (result %d)\n",
           ci->maxSets, ci->pPoolSizes[0].descriptorCount, r == VK_SUCCESS ? "made" : "not made even", most, (int)r);
    return r;
}
static PFN_vkVoidFunction VKAPI_CALL fga_gdpa(VkDevice d, const char *name) {      /* the vkGetDeviceProcAddr AMD gets: fga_pool in place of vkCreateDescriptorPool */
    static int trace = -1;
    PFN_vkVoidFunction f = vkGetDeviceProcAddr(d, name);
    if (trace < 0) trace = getenv("WT_FG_TRACE") && atoi(getenv("WT_FG_TRACE"));
    if (!f && trace) printf("nvn_vk_fg: TEST: AMD asked for %s: the device has no such function (WT_FG_TRACE)\n", name);      /* TEST */
    if (f && !strcmp(name, "vkCreateDescriptorPool")) { fga_pool_real = (PFN_vkCreateDescriptorPool)f; return (PFN_vkVoidFunction)fga_pool; }
    return f;
}
static void fga_msg(uint32_t type, const wchar_t *m) { static int n; if (n++ < 32) printf("nvn_vk_fg: AMD's %s: %ls\n", type ? "warning" : "error", m); }
/* the context for the window texture's size (G.w, G.h, G.fmt: known after the first present) and this scene size.
 * Called from fga_prepare, before anything of this frame uses a context: an old one goes once the GPU is idle. */
static int fga_context(int rw, int rh) {
    if (GA.ok < 0 || !G.w) return 0;
    if (GA.c && GA.dw == G.w && GA.dh == G.h && GA.fmt == G.fmt && rw <= GA.rw && rh <= GA.rh) return 1;
    if (!GA.ok) {
        const char *why = fsr4_load();
        if (why) { fga_off(why, 0); return 0; }
        if (!fsr4_file(A4.dir, L"amd_fidelityfx_framegeneration_vk.dll")) { fga_off("amd_fidelityfx_framegeneration_vk.dll is not beside amd_fidelityfx_loader_vk.dll", 0); return 0; }
    }
    if (GA.c) { vkDeviceWaitIdle(V.device); A4.destroy(&GA.c, NULL); GA.c = NULL; }
    struct FfxApiResource probe; int bad = 0; VTex pv; memset(&pv, 0, sizeof pv); pv.fmt = G.fmt; probe = fsr4_res(&pv, 0, &bad);
    if (bad) { fga_off("the window picture's format has no name in AMD's interface", (unsigned)bad); return 0; }
    memset(&GA.cd, 0, sizeof GA.cd); memset(&GA.ver, 0, sizeof GA.ver); memset(&GA.vk, 0, sizeof GA.vk);
    GA.cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION; GA.cd.header.pNext = &GA.ver.header;
    GA.cd.flags = 0;                               /* an 8-bit picture, depth 0 near with a far plane, vectors at the scene's size without jitter */
    GA.cd.displaySize.width = (uint32_t)G.w; GA.cd.displaySize.height = (uint32_t)G.h;
    if (rw < GA.rw) rw = GA.rw;
    if (rh < GA.rh) rh = GA.rh;
    GA.cd.maxRenderSize.width = (uint32_t)rw; GA.cd.maxRenderSize.height = (uint32_t)rh; GA.cd.backBufferFormat = probe.description.format;
    GA.ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION; GA.ver.header.pNext = &GA.vk.header; GA.ver.version = FFX_FRAMEGENERATION_VERSION;
    GA.vk.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    GA.vk.deviceContext.vkDevice = V.device; GA.vk.deviceContext.vkPhysicalDevice = V.gpu; GA.vk.deviceContext.vkDeviceProcAddr = fga_gdpa;      /* (fga_pool) */
    struct ffxConfigureDescGlobalDebug dbg; memset(&dbg, 0, sizeof dbg);      /* before the context: a failed creation says why */
    dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG; dbg.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION; dbg.fpMessage = fga_msg;
    dbg.debugLevel = getenv("WT_FG_VERBOSE") && atoi(getenv("WT_FG_VERBOSE")) ? FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_VERBOSE : FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    {   /* the frame generation versions AMD's DLLs offer for THIS device (logged once) */
        static int said;
        VkDeviceContext dc = {V.device, V.gpu, vkGetDeviceProcAddr};
        uint64_t n = 0, ids[16]; const char *names[16]; char all[256]; size_t at = 0;
        struct ffxQueryDescGetVersions q; memset(&q, 0, sizeof q);
        q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS; q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION; q.device = &dc; q.outputCount = &n;
        ffxReturnCode_t qr = A4.query(NULL, &q.header);
        all[0] = 0;
        if (qr == FFX_API_RETURN_OK && n) {
            if (n > 16) n = 16;
            q.versionIds = ids; q.versionNames = names;
            if (A4.query(NULL, &q.header) == FFX_API_RETURN_OK)
                for (uint64_t i = 0; i < n; i++) if (names[i] && at < sizeof all) at += (size_t)snprintf(all + at, sizeof all - at, "%s%s", at ? ", " : "", names[i]);
        }
        if (!said++) printf("nvn_vk_fg: AMD's frame generation versions for this GPU: %s (query result %u)\n", all[0] ? all : "none", (unsigned)qr);
    }
    A4.configure(NULL, &dbg.header);
    ffxReturnCode_t r = A4.create(&GA.c, &GA.cd.header, NULL);
    if (r != FFX_API_RETURN_OK || !GA.c) { GA.c = NULL; fga_off("AMD's frame generation context was not created (the GPU or driver may not have it)", r); return 0; }
    struct ffxQueryGetProviderVersion pq; memset(&pq, 0, sizeof pq); pq.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    A4.query(&GA.c, &pq.header);
    GA.ok = 1; GA.dw = G.w; GA.dh = G.h; GA.fmt = G.fmt; GA.rw = rw; GA.rh = rh; GA.prep = 0;
    printf("nvn_vk_fg: AMD frame generation %s ready: pictures of %dx%d (Vulkan format %d), scenes up to %dx%d\n", pq.versionName ? pq.versionName : "(version not told)", G.w, G.h, (int)G.fmt, rw, rh);
    return 1;
}
/* fg_scene (inside fsr_run, the scene's depth read-only, the vectors written): AMD's per-frame setup and its prepare pass */
static void fga_prepare(VTex *vd, int w, int h, int reset) {
    if (!fga_context(w, h)) return;
    VTex *mv = F.img[FI_MV].vt;
    int bad = 0;
    G.id++;
    struct ffxConfigureDescFrameGeneration cf; memset(&cf, 0, sizeof cf);
    cf.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION; cf.frameGenerationEnabled = true;      /* no swapchain, no callbacks: the dispatch below is ours */
    cf.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;      /* (without it AMD's 3.1.6 refuses the setup with result 3: it looks for its swapchain context) */
    cf.generationRect.width = GA.dw; cf.generationRect.height = GA.dh; cf.frameID = G.id;
    if (fg_hud_on() && G.hud.vt && G.hud.vt->fmt == GA.fmt) { cf.HUDLessColor = fsr4_res(G.hud.vt, FFX_API_RESOURCE_STATE_COMPUTE_READ, &bad); cf.HUDLessColor.description.usage &= ~(uint32_t)FFX_API_RESOURCE_USAGE_UAV; }      /* the image is ours for good; its picture of this frame is copied before AMD's pass reads it (fg_draw, fg_make) */
    ffxReturnCode_t r = A4.configure(&GA.c, &cf.header);
    if (r != FFX_API_RETURN_OK) { fga_off("AMD's frame generation took no setup without its swapchain", r); return; }
    struct ffxDispatchDescFrameGenerationPrepareV2 p; memset(&p, 0, sizeof p);
    rc_flush();                                    /* the SDK records into the command buffer itself */
    p.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2; p.frameID = G.id; p.commandList = R.cmd;
    p.renderSize.width = (uint32_t)w; p.renderSize.height = (uint32_t)h;
    p.jitterOffset.x = F.k.jitterOffset[0]; p.jitterOffset.y = F.k.jitterOffset[1]; p.motionVectorScale.x = (float)w; p.motionVectorScale.y = (float)h;      /* as FSR 4 takes them (nvn_vk_fsr4.c) */
    p.frameTimeDelta = F.k.deltaTime * 1000.0f; p.reset = reset != 0; p.viewSpaceToMetersFactor = 1.0f;
    fg_camera(&p.cameraNear, &p.cameraFar, &p.cameraFovAngleVertical);
    vt_layout(mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    p.depth = fsr4_res(vd, FFX_API_RESOURCE_STATE_COMPUTE_READ, &bad); p.motionVectors = fsr4_res(mv, FFX_API_RESOURCE_STATE_COMPUTE_READ, &bad);
    p.motionVectors.description.usage &= ~(uint32_t)FFX_API_RESOURCE_USAGE_UAV;
    {   const float *m = F.c3;                     /* c3: the view matrix in rows [0..15], its inverse in [48..63] (fsr_run) */
        p.cameraRight[0] = m[0]; p.cameraRight[1] = m[1]; p.cameraRight[2] = m[2]; p.cameraUp[0] = m[4]; p.cameraUp[1] = m[5]; p.cameraUp[2] = m[6];
        p.cameraForward[0] = -m[8]; p.cameraForward[1] = -m[9]; p.cameraForward[2] = -m[10]; p.cameraPosition[0] = m[51]; p.cameraPosition[1] = m[55]; p.cameraPosition[2] = m[59]; }
    r = bad ? FFX_API_RETURN_ERROR_PARAMETER : A4.dispatch(&GA.c, &p.header);
    R.pipe_bound = NULL; dsh_forget(); R.dyn_dirty = R.vi_dirty = R.dyn3_dirty = 1;      /* AMD leaves bindings of its own in the command buffer */
    vt_layout(mv, VK_IMAGE_LAYOUT_GENERAL);
    if (r != FFX_API_RETURN_OK) { fga_off("AMD's prepare pass failed", r); return; }
    GA.prep = F.frame;
}
/* fg_make: the picture between the last frame and `vt` into `out`. 0 = none. */
static int fga_run(VTex *vt, VTex *out, int reset) {
    int bad = 0;
    if (GA.ok != 1 || !GA.c || GA.prep != G.scene_frame || GA.dw != vt->w || GA.dh != vt->h || GA.fmt != vt->fmt) return 0;      /* (a new window size: the context follows at the next scene) */
    struct ffxDispatchDescFrameGeneration d; memset(&d, 0, sizeof d);
    rc_flush();
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION; d.commandList = R.cmd;
    /* An sRGB window texture: AMD reads the frame through sRGB views (linear values) and writes its picture in those LINEAR
     * values, not encoded (far too dark on an Intel Arc in Hotel Luigi). So it writes into G.lin, an image made UNORM, and a
     * blit from there into the sRGB `out` encodes them. */
    VTex *dst = G.lin.vt ? G.lin.vt : out;
    vt_layout(vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(dst, VK_IMAGE_LAYOUT_GENERAL); vt_layout(G.hud.vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    d.presentColor = fsr4_res(vt, FFX_API_RESOURCE_STATE_COMPUTE_READ, &bad); d.presentColor.description.usage &= ~(uint32_t)FFX_API_RESOURCE_USAGE_UAV;
    d.outputs[0] = fsr4_res(dst, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, &bad); d.outputs[0].description.usage |= FFX_API_RESOURCE_USAGE_RENDERTARGET;
    d.numGeneratedFrames = 1; d.reset = reset != 0; d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB; d.minMaxLuminance[1] = 200.0f;
    d.generationRect.width = vt->w; d.generationRect.height = vt->h; d.frameID = G.id;
    ffxReturnCode_t r = bad ? FFX_API_RETURN_ERROR_PARAMETER : A4.dispatch(&GA.c, &d.header);
    R.pipe_bound = NULL; dsh_forget(); R.dyn_dirty = R.vi_dirty = R.dyn3_dirty = 1;
    if (r != FFX_API_RETURN_OK) { fga_off("AMD's frame generation pass failed", r); return 0; }
    if (dst != out) fg_blit(dst, out);
    return 1;
}
static void fga_shutdown(void) { if (GA.c) A4.destroy(&GA.c, NULL); memset(&GA, 0, sizeof GA); }

/* ---- dlss: NVIDIA's frame generation feature through NGX (nvn_vk_dlss.c has the runtime: DL) */
static struct {
    int ok;                                        /* 0 not tried, 1 ready, -1 not available (logged once) */
    NgxParam *par; NgxHandle *h; int w, h_; VkFormat fmt;
} GD;
static void fgd_off(const char *why, NgxResult r) {
    if (GD.ok >= 0) { if (r) printf("nvn_vk_fg: DLSS frame generation is off: %s (NGX result 0x%08x)\n", why, r); else printf("nvn_vk_fg: DLSS frame generation is off: %s\n", why); }
    GD.ok = -1;
}
static int fgd_run(Tex *t, VTex *vt, VTex *out, int reset) {
    static const float k_id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const char *const k_null[] = {"DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField", "DLSSG.OutputReal", "DLSSG.OutputDisableInterpolation"};
    static const char *const k_zero_u[] = {
        "DLSSG.ColorBuffersHDR", "DLSSG.DepthInverted", "DLSSG.AutomodeOverrideReset", "DLSSG.NotRenderingGameFrames",
        "DLSSG.OrthoProjection", "DLSSG.MvecDilated", "DLSSG.MvecJittered", "DLSSG.MenuDetectionEnabled",
        "DLSSG.MVecsSubrectBaseX", "DLSSG.MVecsSubrectBaseY", "DLSSG.DepthSubrectBaseX", "DLSSG.DepthSubrectBaseY",
        "DLSSG.HUDLessSubrectBaseX", "DLSSG.HUDLessSubrectBaseY",
        "DLSSG.UISubrectBaseX", "DLSSG.UISubrectBaseY", "DLSSG.UISubrectWidth", "DLSSG.UISubrectHeight",
        "DLSSG.UIAlphaSubrectBaseX", "DLSSG.UIAlphaSubrectBaseY", "DLSSG.UIAlphaSubrectWidth", "DLSSG.UIAlphaSubrectHeight",
        "DLSSG.BidirectionalDistortionFieldSubrectBaseX", "DLSSG.BidirectionalDistortionFieldSubrectBaseY",
        "DLSSG.BidirectionalDistortionFieldSubrectWidth", "DLSSG.BidirectionalDistortionFieldSubrectHeight",
        "DLSSG.BidirectionalDistortionFieldLowPrecision.IsLowPrecision",
        "DLSSG.InputBackbufferSubrectBaseX", "DLSSG.InputBackbufferSubrectBaseY",
        "DLSSG.OutputInterpolatedSubrectBaseX", "DLSSG.OutputInterpolatedSubrectBaseY",
        "DLSSG.OutputRealSubrectBaseX", "DLSSG.OutputRealSubrectBaseY", "DLSSG.OutputRealSubrectWidth", "DLSSG.OutputRealSubrectHeight",
    };
    static const char *const k_zero_f[] = {
        "DLSSG.CameraPinholeOffsetX", "DLSSG.CameraPinholeOffsetY",
        "DLSSG.BidirectionalDistortionFieldLowPrecision.Bias", "DLSSG.BidirectionalDistortionFieldLowPrecision.Scale",
        "DLSSG.MinRelativeLinearDepthObjectSeparation",
    };
    if (GD.ok < 0) return 0;
    if (!GD.ok) {
        wchar_t p[MAX_PATH + 24];
        if (DL.ok < 0 || (DL.ok == 0 && !dlss_setup())) { fgd_off("NGX is not running here (it needs an NVIDIA RTX GPU and nvngx_dlss.dll beside witch-time.exe: see the nvn_vk_dlss lines)", 0); return 0; }
        _snwprintf(p, MAX_PATH + 24, L"%ls\\nvngx_dlssg.dll", DL.dir); p[MAX_PATH + 23] = 0;
        if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) { fgd_off("no nvngx_dlssg.dll beside nvngx_dlss.dll (copy it from a game that has DLSS frame generation)", 0); return 0; }
        NgxParam *cap = NULL; int have = -1;
        if (DL.caps(&cap) == 1 && cap) { ngx_get_i(cap, "FrameGeneration.Available", &have); DL.destroy(cap); }
        printf("nvn_vk_fg: NGX says of frame generation: available = %d (-1: it did not say)\n", have);
        NgxResult r = DL.alloc(&GD.par);
        if (r != 1 || !GD.par) { fgd_off("NGX gave no parameters", r); return 0; }
        GD.ok = 1;
    }
    VTex *vd = F.depth && !F.depth->dead ? F.depth->vk : NULL, *mv = F.img[FI_MV].vt;
    if (!vd || !mv || !F.depth_view) return 0;
    if (!GD.h || GD.w != vt->w || GD.h_ != vt->h || GD.fmt != vt->fmt) {
        if (GD.h) { vkDeviceWaitIdle(V.device); DL.release(GD.h); GD.h = NULL; }      /* (a new window size: rare) */
        ngx_set_u(GD.par, "CreationNodeMask", 1); ngx_set_u(GD.par, "VisibilityNodeMask", 1);
        ngx_set_u(GD.par, "Width", (unsigned)vt->w); ngx_set_u(GD.par, "Height", (unsigned)vt->h);
        ngx_set_u(GD.par, "DLSSG.Width", (unsigned)vt->w); ngx_set_u(GD.par, "DLSSG.Height", (unsigned)vt->h);
        ngx_set_u(GD.par, "DLSSG.BackbufferFormat", (unsigned)(G.ufmt ? G.ufmt : vt->fmt));      /* (the UNORM views of fg_make's images for an sRGB window texture) */
        rc_flush();
        NgxResult r = DL.create1(V.device, R.cmd, 11, GD.par, &GD.h);      /* feature 11: frame generation */
        if (r != 1 || !GD.h) { GD.h = NULL; fgd_off("the frame generation feature was not created (RTX 40 or newer, and a driver that has it)", r); return 0; }
        GD.w = vt->w; GD.h_ = vt->h; GD.fmt = vt->fmt; reset = 1;
        printf("nvn_vk_fg: DLSS frame generation feature made for %dx%d (Vulkan format %d)\n", vt->w, vt->h, (int)vt->fmt);
    }
    if (G.ufmt) fg_copy(vt, G.bb.vt);              /* the frame as an image with a UNORM view (fg_make) */
    EView e;
    eview_of(t, vt, NULL, &e); e.lvl0 = 0; e.nlvl = 1; e.dsmode = 0; e.swz[0] = 2; e.swz[1] = 3; e.swz[2] = 4; e.swz[3] = 5;
    VkImageView bview = vt_view(vt, &e, DIM_2D, 0);
    vt_layout(G.ufmt ? G.bb.vt : vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(vd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    vt_layout(mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(out, VK_IMAGE_LAYOUT_GENERAL);
    NgxRes rb, rd, rm, ro, rh;
    memset(&rb, 0, sizeof rb);
    rb.range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rb.range.levelCount = 1; rb.range.layerCount = 1;
    rd = rm = ro = rh = rb;
    vt_layout(G.hud.vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rh.view = G.ufmt ? G.hud_u : G.hud.lvl[0]; rh.image = G.hud.vt->img; rh.format = G.ufmt ? G.ufmt : G.hud.vt->fmt; rh.width = (unsigned)G.hud.vt->w; rh.height = (unsigned)G.hud.vt->h;
    if (G.ufmt) { rb.view = G.bb_u; rb.image = G.bb.vt->img; rb.format = G.ufmt; } else { rb.view = bview; rb.image = vt->img; rb.format = vt->fmt; } rb.width = (unsigned)vt->w; rb.height = (unsigned)vt->h;
    rd.view = F.depth_view; rd.image = vd->img; rd.format = vd->fmt; rd.width = (unsigned)vd->w; rd.height = (unsigned)vd->h; rd.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    rm.view = F.img[FI_MV].lvl[0]; rm.image = mv->img; rm.format = mv->fmt; rm.width = (unsigned)mv->w; rm.height = (unsigned)mv->h;
    ro.view = G.ufmt ? G.out_u : G.out.lvl[0]; ro.image = out->img; ro.format = G.ufmt ? G.ufmt : out->fmt; ro.width = (unsigned)out->w; ro.height = (unsigned)out->h; ro.rw = 1;
    int hud = fg_hud_on();
    ngx_set_p(GD.par, "DLSSG.Backbuffer", &rb); ngx_set_p(GD.par, "DLSSG.Depth", &rd); ngx_set_p(GD.par, "DLSSG.MVecs", &rm); ngx_set_p(GD.par, "DLSSG.OutputInterpolated", &ro);
    ngx_set_p(GD.par, "DLSSG.HUDLess", hud ? &rh : NULL);
    for (size_t i = 0; i < sizeof k_null / sizeof k_null[0]; i++) ngx_set_p(GD.par, k_null[i], NULL);
    for (size_t i = 0; i < sizeof k_zero_u / sizeof k_zero_u[0]; i++) ngx_set_u(GD.par, k_zero_u[i], 0);
    for (size_t i = 0; i < sizeof k_zero_f / sizeof k_zero_f[0]; i++) ngx_set_f(GD.par, k_zero_f[i], 0.0f);
    ngx_set_p(GD.par, "DLSSG.CameraViewToClip", G.view_to_clip); ngx_set_p(GD.par, "DLSSG.ClipToCameraView", G.clip_to_view);
    ngx_set_p(GD.par, "DLSSG.ClipToLensClip", (void *)k_id);
    ngx_set_p(GD.par, "DLSSG.ClipToPrevClip", G.clip_to_prev); ngx_set_p(GD.par, "DLSSG.PrevClipToClip", G.prev_to_clip);
    ngx_set_u(GD.par, "DLSSG.EnableInterp", 1); ngx_set_u(GD.par, "DLSSG.IsRecording", 1); ngx_set_u(GD.par, "DLSSG.MultiFrameCount", 1); ngx_set_u(GD.par, "DLSSG.MultiFrameIndex", 1);
    ngx_set_u(GD.par, "DLSSG.InputBackbufferSubrectWidth", (unsigned)vt->w); ngx_set_u(GD.par, "DLSSG.InputBackbufferSubrectHeight", (unsigned)vt->h);
    ngx_set_u(GD.par, "DLSSG.OutputInterpolatedSubrectWidth", (unsigned)out->w); ngx_set_u(GD.par, "DLSSG.OutputInterpolatedSubrectHeight", (unsigned)out->h);
    ngx_set_u(GD.par, "DLSSG.HUDLessSubrectWidth", hud ? (unsigned)G.hud.vt->w : 0u); ngx_set_u(GD.par, "DLSSG.HUDLessSubrectHeight", hud ? (unsigned)G.hud.vt->h : 0u);
    ngx_set_u(GD.par, "DLSSG.DepthSubrectWidth", (unsigned)G.scene_w); ngx_set_u(GD.par, "DLSSG.DepthSubrectHeight", (unsigned)G.scene_h);
    ngx_set_u(GD.par, "DLSSG.MVecsSubrectWidth", (unsigned)G.scene_w); ngx_set_u(GD.par, "DLSSG.MVecsSubrectHeight", (unsigned)G.scene_h);
    ngx_set_u(GD.par, "DLSSG.CameraMotionIncluded", 1); ngx_set_u(GD.par, "DLSSG.Reset", (unsigned)(reset != 0));
    ngx_set_f(GD.par, "DLSSG.MvecScaleX", (float)G.scene_w); ngx_set_f(GD.par, "DLSSG.MvecScaleY", (float)G.scene_h);      /* ours are in UV, to the previous position */
    ngx_set_f(GD.par, "DLSSG.MvecInvalidValue", 3.0e38f);
    ngx_set_f(GD.par, "DLSSG.JitterOffsetX", G.jitter[0]); ngx_set_f(GD.par, "DLSSG.JitterOffsetY", G.jitter[1]);
    ngx_set_f(GD.par, "DLSSG.CameraPosX", G.cam_pos[0]); ngx_set_f(GD.par, "DLSSG.CameraPosY", G.cam_pos[1]); ngx_set_f(GD.par, "DLSSG.CameraPosZ", G.cam_pos[2]);
    ngx_set_f(GD.par, "DLSSG.CameraUpX", G.cam_up[0]); ngx_set_f(GD.par, "DLSSG.CameraUpY", G.cam_up[1]); ngx_set_f(GD.par, "DLSSG.CameraUpZ", G.cam_up[2]);
    ngx_set_f(GD.par, "DLSSG.CameraRightX", G.cam_right[0]); ngx_set_f(GD.par, "DLSSG.CameraRightY", G.cam_right[1]); ngx_set_f(GD.par, "DLSSG.CameraRightZ", G.cam_right[2]);
    ngx_set_f(GD.par, "DLSSG.CameraFwdX", G.cam_fwd[0]); ngx_set_f(GD.par, "DLSSG.CameraFwdY", G.cam_fwd[1]); ngx_set_f(GD.par, "DLSSG.CameraFwdZ", G.cam_fwd[2]);
    ngx_set_f(GD.par, "DLSSG.CameraFOV", G.cam_fov); ngx_set_f(GD.par, "DLSSG.CameraNear", G.cam_near); ngx_set_f(GD.par, "DLSSG.CameraFar", G.cam_far);
    ngx_set_f(GD.par, "DLSSG.CameraAspectRatio", G.cam_aspect);
    rc_flush();
    NgxResult r = DL.evaluate(R.cmd, GD.h, GD.par, NULL);
    R.pipe_bound = NULL; dsh_forget(); R.dyn_dirty = R.vi_dirty = R.dyn3_dirty = 1;      /* NGX leaves bindings of its own in the command buffer */
    vt_layout(mv, VK_IMAGE_LAYOUT_GENERAL);
    if (r != 1) { fgd_off("a frame generation call failed", r); return 0; }
    return 1;
}
static void fgd_shutdown(void) { if (GD.ok == 1) { if (GD.h) DL.release(GD.h); if (GD.par) DL.destroy(GD.par); } memset(&GD, 0, sizeof GD); }      /* before dlss_shutdown ends NGX */
static int fg_able(int m) { return m == FG_TEST || (m == FG_FSR ? GA.ok >= 0 : GD.ok >= 0); }      /* the generator chosen has not turned itself off */
#elif defined(WT_IOS)
/* ---- [witchtime] iOS: our own generator (no DLL there). The picture between N-1 and N: frame N without its HUD, each pixel
 * taken from halfway to where it was in N-1 (the camera's motion vectors of fsr_run, in UV to the previous position), and
 * the HUD of N laid over it where N differs from its HUD-less copy. Things that move on their own get the camera's motion
 * only (the vectors have nothing else): they keep their place of N in the made picture. One compute pass, 8x8 groups. */
static const char k_fg_warp[] =
    "#version 450\n#extension GL_EXT_samplerless_texture_functions : require\nlayout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform texture2D cur;\nlayout(set = 0, binding = 1) uniform texture2D bare;\n"
    "layout(set = 0, binding = 2) uniform texture2D mv;\nlayout(set = 0, binding = 3, FMT) writeonly uniform image2D outp;\n"
    "layout(set = 0, binding = 4) uniform sampler lin;\n"
    "layout(push_constant) uniform P { vec4 k; } pc;\n"
    "void main() {\n  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n  if (p.x >= int(pc.k.x) || p.y >= int(pc.k.y)) return;\n"
    "  vec2 uv = (vec2(p) + 0.5) / pc.k.xy;\n  vec2 m = textureLod(sampler2D(mv, lin), uv, 0.0).xy;\n"
    "  if (!(abs(m.x) < 0.5 && abs(m.y) < 0.5)) m = vec2(0.0);\n"
    "  vec4 w = textureLod(sampler2D(bare, lin), clamp(uv + m * pc.k.z, vec2(0.0), vec2(1.0)), 0.0);\n"
    "  vec4 r = texelFetch(cur, p, 0), b = texelFetch(bare, p, 0);\n  vec3 d = abs(r.rgb - b.rgb);\n"
    "  imageStore(outp, p, max(d.r, max(d.g, d.b)) > pc.k.w ? r : w);\n}\n";
static struct { int ok; VkFormat fmt; VkPipeline pipe; VkPipelineLayout pl; VkDescriptorSetLayout dl; VkSampler lin; Tex *t; } GO;
static void fga_prepare(VTex *vd, int w, int h, int reset) { (void)vd; (void)w; (void)h; (void)reset; }
static int fgo_setup(VkFormat fmt) {
    if (GO.ok == 1 && GO.fmt == fmt) return 1;
    if (GO.ok < 0) return 0;
    const char *q = fmt == VK_FORMAT_R8G8B8A8_UNORM ? "rgba8" : fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? "rgb10_a2" : fmt == VK_FORMAT_R16G16B16A16_SFLOAT ? "rgba16f" : NULL;
    if (!q) { printf("nvn_vk_fg: no generated picture: the window picture's format %d has no storage form here\n", (int)fmt); GO.ok = -1; return 0; }
    if (GO.pipe) { vkDeviceWaitIdle(V.device); vkDestroyPipeline(V.device, GO.pipe, NULL); GO.pipe = NULL; }
    if (!GO.dl) {
        VkDescriptorSetLayoutBinding lb[5] = {
            {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; li.bindingCount = 5; li.pBindings = lb;
        VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &GO.dl));
        VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1; pli.pSetLayouts = &GO.dl; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pr;
        VKC(vkCreatePipelineLayout(V.device, &pli, NULL, &GO.pl));
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VKC(vkCreateSampler(V.device, &si, NULL, &GO.lin));
    }
    char src[sizeof k_fg_warp + 16];
    const char *at = strstr(k_fg_warp, "FMT");
    snprintf(src, sizeof src, "%.*s%s%s", (int)(at - k_fg_warp), k_fg_warp, q, at + 3);
    uint64_t h;
    VkShaderModule mod = module_from_glsl(5, src, "frame generation (the picture between two frames)", &h);
    if (!mod) { printf("nvn_vk_fg: no generated picture: our pass did not compile\n"); GO.ok = -1; return 0; }
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = mod; ci.stage.pName = "main"; ci.layout = GO.pl;
    VkResult r = vkCreateComputePipelines(V.device, VK_NULL_HANDLE, 1, &ci, NULL, &GO.pipe);
    vkDestroyShaderModule(V.device, mod, NULL);
    if (r != VK_SUCCESS) { printf("nvn_vk_fg: no generated picture: vkCreateComputePipelines %d\n", (int)r); GO.ok = -1; return 0; }
    GO.ok = 1; GO.fmt = fmt;
    printf("nvn_vk_fg: our generator ready (iOS): the frame without its HUD moved half the camera's motion, its HUD on top; picture format %d (%s)\n", (int)fmt, q);
    return 1;
}
static VkImageView fgo_view(VTex *vt) {            /* the window texture's plain view, kept on it (vt_view: as the DLSS path takes it) */
    EView e;
    eview_of(GO.t, vt, NULL, &e); e.lvl0 = 0; e.nlvl = 1; e.dsmode = 0; e.swz[0] = 2; e.swz[1] = 3; e.swz[2] = 4; e.swz[3] = 5;
    return vt_view(vt, &e, DIM_2D, 0);
}
/* [witchtime] iOS: which motion fits (776c886e: only "not moved" was clean). Each frame with frame generation on, frame N without
 * its HUD is compared at 128x64 points with frame N-1 (kept: FP.prev) fetched at q + c(m) for eight ways c of taking the
 * vector m: none, m, -m, (mx, -my), (-mx, my), 2m, m/2, -2m. The sums of the brightness differences (atomics in a mapped
 * buffer, one slot of four per frame, read three frames later) are added up over the frames where the camera moved and
 * printed as an nvn_vk_fgfit line every 120 of them: the way with the smallest error is how the vectors should be read. */
static const char k_fg_fit[] =
    "#version 450\n#extension GL_EXT_samplerless_texture_functions : require\nlayout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform texture2D cur;\nlayout(set = 0, binding = 1) uniform texture2D prev;\n"
    "layout(set = 0, binding = 2) uniform texture2D mv;\nlayout(set = 0, binding = 3) uniform sampler lin;\n"
    "layout(set = 0, binding = 4, std430) buffer B { uint e[]; } b;\n"
    "layout(push_constant) uniform P { uvec4 k; } pc;\n"
    "float lum(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "void main() {\n  uvec2 g = gl_GlobalInvocationID.xy;\n  if (g.x >= 128u || g.y >= 64u) return;\n"
    "  vec2 uv = (vec2(g) + 0.5) / vec2(128.0, 64.0);\n  vec2 m = textureLod(sampler2D(mv, lin), uv, 0.0).xy;\n"
    "  if (!(abs(m.x) < 0.5 && abs(m.y) < 0.5)) return;\n"
    "  float c = lum(textureLod(sampler2D(cur, lin), uv, 0.0).rgb);\n"
    "  vec2 w[8] = vec2[8](vec2(0.0), m, -m, vec2(m.x, -m.y), vec2(-m.x, m.y), 2.0 * m, 0.5 * m, -2.0 * m);\n"
    "  uint o = pc.k.x * 16u;\n"
    "  for (int i = 0; i < 8; i++) {\n    float p = lum(textureLod(sampler2D(prev, lin), clamp(uv + w[i], vec2(0.0), vec2(1.0)), 0.0).rgb);\n"
    "    atomicAdd(b.e[o + uint(i)], uint(abs(c - p) * 1024.0));\n  }\n"
    "  atomicAdd(b.e[o + 8u], uint(length(m * vec2(pc.k.yz)) * 16.0));\n  atomicAdd(b.e[o + 9u], 1u);\n}\n";
static struct { int ok; FImg prev; LONG64 prev_frame; VkPipeline pipe; VkPipelineLayout pl; VkDescriptorSetLayout dl; VkBuffer buf; VMem mem; LONG64 slot_frame[4]; double sum[8]; int n, total; double good; LONG64 warped, kept; } FP;
static void fgfit_read(void) {
    uint32_t *e = FP.mem.map;
    if (!e) return;
    for (int s = 0; s < 4; s++) {
        if (!FP.slot_frame[s] || FP.slot_frame[s] > F.frame - 3) continue;
        uint32_t *q = e + s * 16;
        if (q[9] > 1000 && (double)q[8] / 16.0 / (double)q[9] > 2.0 && q[0] > 0) {      /* the camera moved: more than 2 pixels on average */
            FP.good = FP.good * 0.85 + ((double)q[1] < 0.85 * (double)q[0] ? 0.15 : 0.0);      /* the vectors beat "not moved" lately: the pictures are moved by them (fga_run) */
            for (int i = 0; i < 8; i++) FP.sum[i] += (double)q[i] / (double)q[0];
            if (++FP.n == 120 && FP.total < 10) {
                static const char *const nm[8] = {"none", "m", "-m", "(mx,-my)", "(-mx,my)", "2m", "m/2", "-2m"};
                int best = 0;
                for (int i = 1; i < 8; i++) if (FP.sum[i] < FP.sum[best]) best = i;
                printf("nvn_vk_fgfit: 120 moving frames, error against \"none\" = 1: m %.2f, -m %.2f, (mx,-my) %.2f, (-mx,my) %.2f, 2m %.2f, m/2 %.2f, -2m %.2f: best %s\n",
                       FP.sum[1] / 120, FP.sum[2] / 120, FP.sum[3] / 120, FP.sum[4] / 120, FP.sum[5] / 120, FP.sum[6] / 120, FP.sum[7] / 120, nm[best]);
                memset(FP.sum, 0, sizeof FP.sum); FP.n = 0; FP.total++;
            } else if (FP.n >= 120) { memset(FP.sum, 0, sizeof FP.sum); FP.n = 0; }
        }
        memset(q, 0, 16 * 4); FP.slot_frame[s] = 0;
    }
}
static void fgfit_run(VTex *mv) {
    if (FP.ok < 0) return;
    VTex *h = G.hud.vt;
    if (!FP.ok) {
        FP.good = 1.0;
        VkDescriptorSetLayoutBinding lb[5] = {
            {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}, {3, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; li.bindingCount = 5; li.pBindings = lb;
        VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        uint64_t hh;
        FP.ok = -1;
        if (vkCreateDescriptorSetLayout(V.device, &li, NULL, &FP.dl) != VK_SUCCESS) return;
        pli.setLayoutCount = 1; pli.pSetLayouts = &FP.dl; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pr;
        if (vkCreatePipelineLayout(V.device, &pli, NULL, &FP.pl) != VK_SUCCESS) return;
        VkShaderModule mod = module_from_glsl(5, k_fg_fit, "frame generation (the vectors' fit)", &hh);
        if (!mod) return;
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = mod; ci.stage.pName = "main"; ci.layout = FP.pl;
        VkResult r = vkCreateComputePipelines(V.device, VK_NULL_HANDLE, 1, &ci, NULL, &FP.pipe);
        vkDestroyShaderModule(V.device, mod, NULL);
        if (r != VK_SUCCESS) return;
        FP.buf = vbuf_new(4 * 16 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &FP.mem);
        if (!FP.mem.map) return;
        memset(FP.mem.map, 0, 4 * 16 * 4);
        FP.ok = 1;
        printf("nvn_vk_fgfit: measuring which way the motion vectors fit (with frame generation on, while the camera moves)\n");
    }
    fgfit_read();
    if (!FP.prev.vt || FP.prev.vt->w != h->w || FP.prev.vt->h != h->h || FP.prev.vt->fmt != h->fmt) {
        if (FP.prev.vt) vt_garbage(FP.prev.vt);
        memset(&FP.prev, 0, sizeof FP.prev);
        fsr_img(&FP.prev, h->fmt, h->w, h->h, 1, 0); FP.prev.vt->layout = VK_IMAGE_LAYOUT_GENERAL; FP.prev_frame = 0;
    }
    int slot = (int)(F.frame & 3);
    if (FP.prev_frame == F.frame - 1 && !FP.slot_frame[slot]) {
        vt_layout(h, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(FP.prev.vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        VkDescriptorImageInfo ii[4]; VkDescriptorBufferInfo bi = {FP.buf, 0, VK_WHOLE_SIZE}; VkWriteDescriptorSet w[5];
        memset(ii, 0, sizeof ii); memset(w, 0, sizeof w);
        ii[0].imageView = G.hud.all; ii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[1].imageView = FP.prev.all; ii[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[2].imageView = F.img[FI_MV].all; ii[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ii[3].sampler = GO.lin;
        for (int i = 0; i < 5; i++) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstBinding = (uint32_t)i; w[i].descriptorCount = 1;
            if (i == 4) { w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[i].pBufferInfo = &bi; }
            else { w[i].descriptorType = i == 3 ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w[i].pImageInfo = &ii[i]; }
        }
        uint32_t k[4] = {(uint32_t)slot, (uint32_t)h->w, (uint32_t)h->h, 0};
        vkCmdBindPipeline(R.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, FP.pipe);
        vkCmdPushDescriptorSetKHR(R.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, FP.pl, 0, 5, w);
        vkCmdPushConstants(R.cmd, FP.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof k, k);
        vkCmdDispatch(R.cmd, 16, 8, 1);
        fsr_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        FP.slot_frame[slot] = F.frame;
        R.pipe_bound = NULL; dsh_forget(); R.dyn_dirty = R.vi_dirty = R.dyn3_dirty = 1;
    }
    fg_copy(h, FP.prev.vt);                         /* this frame's, for the next */
    FP.prev_frame = F.frame;
    cmd_begin();
}
static int fga_run(VTex *vt, VTex *out, int reset) {
    VTex *mv = F.img[FI_MV].vt;
    if (!mv || !G.hud.vt || !GO.t || !(out->storage & 1)) { fg_say(10, "the picture or the motion vectors are not there (or no storage use for the picture)"); return 0; }
    if (!fgo_setup(out->fmt)) return 0;
    pass_end();
    cmd_begin();
    if (!reset) fgfit_run(mv); else FP.prev_frame = 0;      /* [witchtime] iOS: which way the vectors fit (above) */
    vt_layout(vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(G.hud.vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    vt_layout(mv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); vt_layout(out, VK_IMAGE_LAYOUT_GENERAL);
    VkDescriptorImageInfo ii[5]; VkWriteDescriptorSet w[5];
    memset(ii, 0, sizeof ii); memset(w, 0, sizeof w);
    ii[0].imageView = fgo_view(vt); ii[0].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ii[1].imageView = G.hud.all; ii[1].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ii[2].imageView = F.img[FI_MV].all; ii[2].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ii[3].imageView = G.out.lvl[0]; ii[3].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ii[4].sampler = GO.lin;
    for (int i = 0; i < 5; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[i].dstBinding = (uint32_t)i; w[i].descriptorCount = 1; w[i].pImageInfo = &ii[i];
        w[i].descriptorType = i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : i == 4 ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    }
    int wm = gfx_options()->fg_warp;      /* the menu's test (9fe04d93: doubled while the camera turned) */
    int move = wm == 0 && !reset && !(FP.ok > 0 && FP.good < 0.5);      /* [witchtime] default: moved only while the vectors fit (fgfit_read); else the frame as it is */
    if (wm == 0 && !reset) { if (move) FP.warped++; else FP.kept++; }
    if ((FP.warped + FP.kept) % 3600 == 0 && FP.warped + FP.kept) printf("nvn_vk_fgfit: of the last pictures %lld moved by the vectors, %lld not (they did not fit)\n", (long long)FP.warped, (long long)FP.kept);
    float k[4] = {(float)out->w, (float)out->h, reset || wm == 2 || (wm == 0 && !move) ? 0.0f : wm == 1 ? 0.5f : -0.5f, 3.0f / 255.0f};      /* half a frame back: a point at q of the made picture is at q - mv/2 in frame N (mv: N to N-1); a reset (a cut): unmoved */
    vkCmdBindPipeline(R.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, GO.pipe);
    vkCmdPushDescriptorSetKHR(R.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, GO.pl, 0, 5, w);
    vkCmdPushConstants(R.cmd, GO.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof k, k);
    vkCmdDispatch(R.cmd, (uint32_t)(out->w + 7) / 8, (uint32_t)(out->h + 7) / 8, 1);
    fsr_barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    R.pipe_bound = NULL; dsh_forget(); R.dyn_dirty = R.vi_dirty = R.dyn3_dirty = 1;
    vt_layout(mv, VK_IMAGE_LAYOUT_GENERAL);
    return 1;
}
static int fgd_run(Tex *t, VTex *vt, VTex *out, int reset) { (void)t; (void)vt; (void)out; (void)reset; fg_say(9, "this build has DLSS frame generation on Windows only"); return 0; }
static void fga_shutdown(void) {}
static void fgd_shutdown(void) {}
static int fg_able(int m) { return m == FG_TEST || GO.ok >= 0; }      /* [witchtime] iOS: our generator has not turned itself off */
#else
static void fga_prepare(VTex *vd, int w, int h, int reset) { (void)vd; (void)w; (void)h; (void)reset; }
static int fga_run(VTex *vt, VTex *out, int reset) { (void)vt; (void)out; (void)reset; fg_say(8, "AMD ships its frame generation DLLs for Windows only"); return 0; }
static int fgd_run(Tex *t, VTex *vt, VTex *out, int reset) { (void)t; (void)vt; (void)out; (void)reset; fg_say(9, "this build has DLSS frame generation on Windows only"); return 0; }
static void fga_shutdown(void) {}
static void fgd_shutdown(void) {}
static int fg_able(int m) { return m == FG_TEST; }
#endif

/* ---- the host */
static void fg_m4_ngx(float out[16], const double m[16]) {      /* column-vector row-major -> row-vector row-major (transposed) for NGX */
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) out[r * 4 + c] = (float)m[c * 4 + r];
}
/* fsr_run, once the frame's motion vectors are written and with the scene's depth read-only */
static void fg_scene(VTex *vd, int w, int h, int reset, const double mm[16], double jx, double jy) {
    if (!fg_mode()) return;
    G.scene_frame = F.frame; G.scene_w = w; G.scene_h = h; G.scene_reset = reset;
    const float *m = F.c3;
    double p[16], pi[16], mmi[16];
    for (int i = 0; i < 16; i++) p[i] = m[16 + i];
    for (int c = 0; c < 4; c++) { p[c] -= jx * p[12 + c]; p[4 + c] -= jy * p[12 + c]; }      /* unjittered projection (matches fsr_run's vp) */
    fsr_inv4(p, pi); fsr_inv4(mm, mmi);
    fg_m4_ngx(G.view_to_clip, p); fg_m4_ngx(G.clip_to_view, pi);
    fg_m4_ngx(G.clip_to_prev, mm); fg_m4_ngx(G.prev_to_clip, mmi);
    G.cam_pos[0] = m[51]; G.cam_pos[1] = m[55]; G.cam_pos[2] = m[59];
    G.cam_right[0] = m[0]; G.cam_right[1] = m[1]; G.cam_right[2] = m[2];
    G.cam_up[0] = m[4]; G.cam_up[1] = m[5]; G.cam_up[2] = m[6];
    G.cam_fwd[0] = -m[8]; G.cam_fwd[1] = -m[9]; G.cam_fwd[2] = -m[10];
    fg_camera(&G.cam_near, &G.cam_far, &G.cam_fov);
    G.cam_aspect = m[16] > 0.0f && m[21] > 0.0f ? m[21] / m[16] : (h > 0 ? (float)w / (float)h : 16.0f / 9.0f);
    G.jitter[0] = F.k.jitterOffset[0]; G.jitter[1] = F.k.jitterOffset[1];
    if (fg_mode() == FG_FSR) fga_prepare(vd, w, h, reset);
}
/* the timer thread: at G.due it posts the present of the kept real frame to the render thread */
static DWORD WINAPI fg_timer(LPVOID arg) {
    (void)arg;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    for (;;) {
        EnterCriticalSection(&G.lock);
        while (!G.armed) SleepConditionVariableCS(&G.cv, &G.lock, INFINITE);
        LONG64 due = G.due; G.armed = 0;
        LeaveCriticalSection(&G.lock);
        for (;;) {
            LONG64 left = due - tk();
            if (left <= 0) break;
            DWORD ms = (DWORD)(left * 1000 / fq.QuadPart);
            Sleep(ms > 1 ? ms - 1 : 0);                /* the last millisecond in short yields: Sleep(1) can take two */
        }
        nvn_front_post_fg_flush();
    }
    return 0;
}
/* render thread: the generated picture went to the window now; the real frame follows half a game frame later */
static void fg_arm(void) {
    if (!G.thread) { InitializeCriticalSection(&G.lock); InitializeConditionVariable(&G.cv); G.thread = CreateThread(NULL, 0, fg_timer, NULL, 0, NULL); }
    EnterCriticalSection(&G.lock); G.due = tk() + G.half; G.armed = 1; LeaveCriticalSection(&G.lock);
    WakeConditionVariable(&G.cv);
    G.shown++;
    display_fg_picture();                          /* display.c: the overlay's on-screen rate */
}
static void fg_free(void) {                        /* the pictures of the last window size (their views go with them) */
    vt_garbage(G.out.vt); vt_garbage(G.hud.vt); if (G.bb.vt) vt_garbage(G.bb.vt); if (G.lin.vt) vt_garbage(G.lin.vt);
    memset(&G.out, 0, sizeof G.out); memset(&G.hud, 0, sizeof G.hud); memset(&G.bb, 0, sizeof G.bb); memset(&G.lin, 0, sizeof G.lin);
    G.out_u = G.hud_u = G.bb_u = VK_NULL_HANDLE; G.ufmt = 0;
}
/* vk_present2, render thread, before the swapchain part: the picture to show BEFORE the frame `vt` (the game's window
 * texture `t`), or NULL: frame generation off, no scene in this frame, or the generator could not. */
static VTex *fg_make(Tex *t, VTex *vt, LONG64 now) {
    int mode = fg_mode();
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    {   /* half a game frame, from the time between the last two present jobs (60 fps: 8.3 ms), within 240 .. 20 fps */
        LONG64 d = G.t_prev ? now - G.t_prev : fq.QuadPart / 60;
        if (d < fq.QuadPart / 240) d = fq.QuadPart / 240;
        if (d > fq.QuadPart / 20) d = fq.QuadPart / 20;
        G.half = d / 2; G.t_prev = now;
    }
    double hz = display_refresh_hz();
    int fifo = V.mode == VK_PRESENT_MODE_FIFO_KHR || V.mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    /* A present mode that waits for the display (vsync = on, or mailbox where the driver lacks it) on a display of 120 Hz
     * and more: the game is released at half the refresh at most (display.c), two presents each. Never under 60: below a
     * 120 Hz display frame generation stands aside as before (eva142's 60 exact steps a second, the 2-pass cadence). */
    int half = (int)(hz / 2.0 + 0.5);
    int cap = mode && fg_able(mode) && fifo && half >= 60 && (mode == FG_TEST || gfx_options()->upscaler || FG_MVONLY) ? half : 0, paced = display_fg_cap(cap);      /* (upscaler = off: no generation below, no cap) */
    if (!mode) { if (G.out.vt) { fg_free(); G.w = 0; } return NULL; }
    if (G.w != vt->w || G.h != vt->h || G.fmt != vt->fmt || !G.out.vt) {
        if (G.out.vt) fg_free();
        cmd_begin();
        /* An sRGB window texture (the usual one) has no storage, and DLSS frame generation writes its picture from a compute
         * pass: into an image without storage it wrote nothing (black pictures, RTX 5070 Ti in Hotel Luigi). So with such a
         * format the pictures it reads and writes are images of ours that also have UNORM storage views (the same bits: it
         * works on the encoded values, as on a game's UNORM swapchain), and the frame itself goes in as a copy (bb). */
        VkFormat uf = fsr_unorm_of(vt->fmt);
        int ustore = uf && fmt_supported(uf, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT), mut = !fmt_supported(vt->fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && ustore ? 4 : 0;
        fsr_img(&G.hud, vt->fmt, vt->w, vt->h, 1, mut); G.hud.vt->layout = VK_IMAGE_LAYOUT_GENERAL; G.hud_frame = 0;
        fsr_img(&G.out, vt->fmt, vt->w, vt->h, 1, 2 | mut | (fmt_supported(vt->fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ? 1 : 0));
        G.out.vt->layout = VK_IMAGE_LAYOUT_GENERAL;
        if (mut) {
            fsr_img(&G.bb, vt->fmt, vt->w, vt->h, 1, mut); G.bb.vt->layout = VK_IMAGE_LAYOUT_GENERAL;
            G.out_u = fsr_unorm_view(G.out.vt); G.hud_u = fsr_unorm_view(G.hud.vt); G.bb_u = fsr_unorm_view(G.bb.vt); G.ufmt = uf;
            G.hud.vt->storage &= 1; G.bb.vt->storage &= 1;
        }
        G.out.vt->storage &= 1;                     /* (VTex.storage as fsr4_res reads it: made with storage usage) */
        if (ustore) { fsr_img(&G.lin, uf, vt->w, vt->h, 1, 3); G.lin.vt->layout = VK_IMAGE_LAYOUT_GENERAL; G.lin.vt->storage &= 1; }      /* fga_run */
        G.w = vt->w; G.h = vt->h; G.fmt = vt->fmt; G.last = 0;
        printf("nvn_vk_fg: frame generation (%s): pictures of %dx%d, Vulkan format %d, present mode %s\n", mode == FG_FSR ? "fsr" : mode == FG_DLSS ? "dlss" : "test", vt->w, vt->h, (int)vt->fmt, V.mode >= 0 && V.mode < 4 ? k_mode[V.mode] : "?");
    }
#ifdef WT_IOS
    {   /* (as SMO-iOS) the game not holding its 60: no made pictures for 3 s (each real frame shown twice); a made picture
         * between frames that come late moves back and forth. Late: over 18 ms since the frame before, in 6 of the last 60. */
        static uint8_t lt[60]; static int li, nlate; static LONG64 paused_until;
        int late = (double)(now - (G.t_prev_ios ? G.t_prev_ios : now)) > 0.018 * (double)fq.QuadPart;
        G.t_prev_ios = now;
        nlate += late - lt[li]; lt[li] = (uint8_t)late; li = (li + 1) % 60;
        if (nlate >= 6) { if (now >= paused_until) printf("nvn_vk_fg: paused: the game is not holding 60 fps (%d of the last 60 frames late); each frame shown twice for 3 s\n", nlate); paused_until = now + 3 * fq.QuadPart; }
        if (now < paused_until) return NULL;
    }
    if (0)
#endif
    if (mode != FG_TEST && !gfx_options()->upscaler) { fg_say(0, "it needs an upscaler mode (upscaler = fsr3 or any other but off): the motion vectors come from there"); return NULL; }
    if (mode != FG_TEST && G.scene_frame != F.frame - 1) return NULL;      /* fsr_run did not run in this frame: a menu or a movie (F.frame was counted on by fsr_present) */
    {   /* two presents a game frame through a present mode that waits for the display: the display must show twice the game's
         * rate (under the cap above it does: the time between two frames is not checked then, its jitter would skip frames) */
        if (fifo && hz > 0 && !(cap && paced <= cap) && hz < 1.9 * (double)fq.QuadPart / (double)(2 * G.half)) {
            fg_say(1, "the display shows fewer than twice the game's frames a second and the present mode waits for it (the game would be slowed down): a 120 Hz display for 60 fps, or vsync = off");
            return NULL;
        }
    }
    VTex *out = G.out.vt;
    int reset = G.last != F.frame - 1 || G.scene_reset, ok;
    cmd_begin();
    if (G.hud_frame != F.frame - 1) fg_copy(vt, G.hud.vt);      /* no second draw into the window texture in this frame: nothing lay over the scene */
    {   /* TEST ONLY: WT_FG_HUDSHOT=<frame>: that frame and its picture without the HUD as two BMP files in WT_SHOT_DIR. The
         * screenshot reads the game's own textures only, so the second goes through the window texture: that one frame is
         * shown without its HUD. */
        static int shot = -2;
        if (shot == -2) { const char *e = getenv("WT_FG_HUDSHOT"); shot = e ? atoi(e) : -1; }
        if (shot > 0 && F.frame >= shot) {
            char path[300]; const char *dir = getenv("WT_SHOT_DIR");
            snprintf(path, sizeof path, "%s%sfg_frame_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)F.frame); save_bmp_vk(path, vt);
            fg_copy(G.hud.vt, vt);
            snprintf(path, sizeof path, "%s%sfg_hudless_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)F.frame); save_bmp_vk(path, vt);
            printf("nvn_vk_fg: TEST: the frame and its picture without the HUD saved at F.frame %lld (HUD-less copy of this frame: %s)\n", (long long)F.frame, G.hud_frame == F.frame - 1 ? "yes" : "no, the whole frame");
            shot = -1;
        }
    }
    if (mode == FG_TEST) {                         /* the real frame once more: only the pacing is new */
        fg_copy(vt, out);
        ok = 1;
    } else {
#ifdef WT_IOS
        GO.t = t;
#endif
        ok = mode == FG_FSR ? fga_run(vt, out, reset) : fgd_run(t, vt, out, reset);
    }
    if (!ok) return NULL;
    out->rs = vt->rs; out->sx = vt->sx; out->sy = vt->sy;      /* shown through the same crop and reduction as the frame */
    G.last = F.frame;
    if (G.runs++ == 0) printf("nvn_vk_fg: first generated picture (%s), the real frame follows %.2f ms later\n", mode == FG_FSR ? "fsr" : mode == FG_DLSS ? "dlss" : "test", (double)G.half * 1000.0 / (double)fq.QuadPart);
    else if (G.runs % 3600 == 0) printf("nvn_vk_fg: %lld generated pictures, %lld shown ahead of their frame\n", (long long)G.runs, (long long)G.shown);
    return out;
}
static void fg_shutdown(void) { fga_shutdown(); fgd_shutdown(); }      /* fsr_shutdown, before DLSS and FSR 4 go: the GPU is idle (the images go with the others) */
