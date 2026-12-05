/* wt_glslang.dll - GLSL (Vulkan dialect) -> SPIR-V through the glslang library, behind a C function.
 *
 * Why a DLL: the glslang 16.6.0 release libraries (reference\upstream\glslang-16.6.0\lib) are MSVC C++ objects built
 * against the DLL C runtime (/MD); the game exe is C, linked by clang. The DLL keeps glslang and its runtime on its own
 * side; the exe loads it with LoadLibrary (plan\phases\V1_vulkan.md, section 4). Build: build_glslang.bat (MSVC).
 *
 * stage: 0 vertex, 1 fragment, 5 compute (the MX_* numbers of mx_translate.h).
 * Returns 1 and a malloc'ed word array (free it with wt_spirv_free), or 0 with the compiler's messages in log.
 * Thread-safe: glslang's process initialisation is done once, shaders and programs are per call. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#ifdef __APPLE__
#include <spirv-tools/libspirv.h>
#endif
#ifdef WT_IOS
#include <pthread.h>
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <time.h>
/* [witchtime] iOS: the large sources (256 KB of GLSL and more) are compiled one at a time, glslang and SPIRV-Tools' optimizer
 * together, and each is logged with the memory before and after: the first start's preparation took the app from 0.7 to 4.9
 * GB within two seconds with two workers on it while the jobs' own copies were small (malloc 1.8 GB after 74 stages) */
static pthread_mutex_t g_big_lock = PTHREAD_MUTEX_INITIALIZER;
static long long mem_mb(long long *mal) {
    task_vm_info_data_t vi; mach_msg_type_number_t c = TASK_VM_INFO_COUNT; malloc_statistics_t ms;
    memset(&vi, 0, sizeof vi); task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &c);
    memset(&ms, 0, sizeof ms); malloc_zone_statistics(NULL, &ms);
    *mal = (long long)(ms.size_in_use >> 20);
    return (long long)(vi.phys_footprint >> 20);
}
static int compile_one(int stage, const char *src, uint32_t **words, size_t *count, char *log, size_t log_size);
__declspec(dllexport) int wt_glsl_to_spirv(int stage, const char *src, uint32_t **words, size_t *count, char *log, size_t log_size) {
    size_t n = strlen(src);
    if (n < (256u << 10)) return compile_one(stage, src, words, count, log, log_size);
    pthread_mutex_lock(&g_big_lock);
    long long m0, f0 = mem_mb(&m0), m1, f1;
    struct timespec ts0, ts1; clock_gettime(CLOCK_MONOTONIC, &ts0);
    printf("glslang: a large source (%zu KB, stage %d): compiled alone; memory %lld MB (malloc %lld)\n", n >> 10, stage, f0, m0); fflush(stdout);
    int ok = compile_one(stage, src, words, count, log, log_size);
    f1 = mem_mb(&m1);
    printf("glslang: the large source (%zu KB): %s, %zu KB of SPIR-V, %lu ms; memory %lld MB (malloc %lld) after\n", n >> 10, ok ? "ok" : "FAILED", ok ? (*count * 4) >> 10 : 0, (clock_gettime(CLOCK_MONOTONIC, &ts1), (unsigned long)((ts1.tv_sec - ts0.tv_sec) * 1000 + (ts1.tv_nsec - ts0.tv_nsec) / 1000000)), f1, m1); fflush(stdout);
    pthread_mutex_unlock(&g_big_lock);
    return ok;
}
#define wt_glsl_to_spirv compile_one
#endif

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_once(PINIT_ONCE once, PVOID arg, PVOID *ctx) { (void)once; (void)arg; (void)ctx; return glslang_initialize_process() != 0; }

__declspec(dllexport) void wt_spirv_free(uint32_t *words) { free(words); }

#ifdef WT_IOS
static
#else
__declspec(dllexport)
#endif
int wt_glsl_to_spirv(int stage, const char *src, uint32_t **words, size_t *count, char *log, size_t log_size) {
    glslang_input_t in;
    int ok = 0;
    if (log && log_size) log[0] = 0;
    *words = NULL; *count = 0;
    if (!InitOnceExecuteOnce(&g_once, init_once, NULL, NULL)) { if (log) snprintf(log, log_size, "glslang_initialize_process failed"); return 0; }
    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = stage == 0 ? GLSLANG_STAGE_VERTEX : stage == 1 ? GLSLANG_STAGE_FRAGMENT : stage == 3 ? GLSLANG_STAGE_TESSCONTROL : stage == 4 ? GLSLANG_STAGE_TESSEVALUATION : stage == 5 ? GLSLANG_STAGE_COMPUTE : GLSLANG_STAGE_COUNT;
    if (in.stage == GLSLANG_STAGE_COUNT) { if (log) snprintf(log, log_size, "stage %d is not vertex (0), fragment (1), tessellation control (3) / evaluation (4) or compute (5)", stage); return 0; }
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_3;
    in.target_language = GLSLANG_TARGET_SPV;
    in.target_language_version = GLSLANG_TARGET_SPV_1_6;
    in.code = src;
    in.default_version = 460;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT | GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT;
    in.resource = glslang_default_resource();
    glslang_shader_t *sh = glslang_shader_create(&in);
    glslang_program_t *pr = NULL;
    if (!sh) { if (log) snprintf(log, log_size, "glslang_shader_create failed"); return 0; }
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        if (log) snprintf(log, log_size, "%s%s", glslang_shader_get_info_log(sh), glslang_shader_get_info_debug_log(sh));
        goto done;
    }
    pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, in.messages)) {
        if (log) snprintf(log, log_size, "%s%s", glslang_program_get_info_log(pr), glslang_program_get_info_debug_log(pr));
        goto done;
    }
    glslang_program_SPIRV_generate(pr, in.stage);
    {
        size_t n = glslang_program_SPIRV_get_size(pr);
        const char *msg = glslang_program_SPIRV_get_messages(pr);
        if (msg && msg[0] && log) snprintf(log, log_size, "%s", msg);
        if (n) {
            *words = malloc(n * sizeof(uint32_t));
            if (*words) { glslang_program_SPIRV_get(pr, *words); *count = n; ok = 1; }
        }
#ifdef __APPLE__
        static long opt_from = -1;                 /* WT_VK_SPVOPT=<words>: modules of that many words or more (0 = every one, -1 = none) */
        if (opt_from == -1) { const char *e = getenv("WT_VK_SPVOPT"); opt_from = e ? (atol(e) < 0 ? -2 : atol(e)) : 32768; }
#ifdef WT_IOS
        /* [witchtime] iOS: fragment stages only. Two vertex stages of 22 KB of code (B3's first start) took malloc from 0.2 to
         * 4.9 GB within five seconds with the finished count standing still, the app ended by iOS; the optimizer is what the
         * Metal compiler needed for the largest fragment stages (below). One at a time, each logged. */
        if (ok && stage != 1 && opt_from >= 0 && *count >= (size_t)opt_from) {
            static int said;
            if (!said++) { printf("spirv-opt: iOS: vertex and other non-fragment stages are not optimized (the first was %zu KB)\n", (*count * 4) >> 10); fflush(stdout); }
        }
        if (ok && stage == 1 && opt_from >= 0 && *count >= (size_t)opt_from) {
            static pthread_mutex_t opt_lock = PTHREAD_MUTEX_INITIALIZER;
            pthread_mutex_lock(&opt_lock);
            long long om0, of0 = mem_mb(&om0);
            struct timespec ot0, ot1; clock_gettime(CLOCK_MONOTONIC, &ot0);
            size_t was = *count;
#else
        if (ok && opt_from >= 0 && *count >= (size_t)opt_from) {
#endif
            /* [witchtime] macOS: the large modules (128 KB and more: optimizing all 8,000 doubled the first-run
             * preparation) go through SPIRV-Tools' optimizer (its performance passes, as `spirv-opt -O`). The translator
             * keeps every register in a variable; MoltenVK turns the module into Metal source as it stands, and Apple's
             * Metal compiler gave up on the largest fragment stages (535 KB of SPIR-V became 734,000 lines: "Shader
             * library compile failed", XPC_ERROR_CONNECTION_INTERRUPTED): the lighting pass was refused and the world
             * stayed black. With the variables turned into values the same stage is 38,000 lines and compiles in under a
             * second (docs/STATUS.md, "macOS"). A module the optimizer cannot take stays as it was. */
            spv_optimizer_t *opt = spvOptimizerCreate(SPV_ENV_VULKAN_1_3);
            spv_optimizer_options oo = spvOptimizerOptionsCreate();
            spv_binary out = NULL;
            spvOptimizerOptionsSetRunValidator(oo, false);
            spvOptimizerRegisterPerformancePasses(opt);
            if (spvOptimizerRun(opt, *words, *count, &out, oo) == SPV_SUCCESS && out && out->wordCount) {
                uint32_t *w = malloc(out->wordCount * sizeof(uint32_t));
                if (w) { memcpy(w, out->code, out->wordCount * sizeof(uint32_t)); free(*words); *words = w; *count = out->wordCount; }
            }
            if (out) spvBinaryDestroy(out);
            spvOptimizerOptionsDestroy(oo);
            spvOptimizerDestroy(opt);
#ifdef WT_IOS
            long long om1, of1 = mem_mb(&om1);
            clock_gettime(CLOCK_MONOTONIC, &ot1);
            long ms_ = (long)((ot1.tv_sec - ot0.tv_sec) * 1000 + (ot1.tv_nsec - ot0.tv_nsec) / 1000000);
            if (ms_ > 500 || of1 - of0 > 200) { printf("spirv-opt: a fragment stage of %zu KB -> %zu KB in %ld ms; memory %lld -> %lld MB (malloc %lld -> %lld)\n", (was * 4) >> 10, (*count * 4) >> 10, ms_, of0, of1, om0, om1); fflush(stdout); }
            pthread_mutex_unlock(&opt_lock);
#endif
        }
#endif
    }
done:
    if (pr) glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return ok;
}
