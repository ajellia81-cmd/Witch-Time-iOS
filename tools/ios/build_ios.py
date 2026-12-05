#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the iOS app: build/ios/WitchTime.ipa, unsigned (for LiveContainer, or to sign yourself with SideStore / AltStore).

    python3 tools/ios/build_ios.py [--check] [--dump <folder>] [--steps deps,game,runtime,app] [-j N]

On a Mac with Xcode (opened once), CMake, Ninja, Rust and Python 3 (brew install cmake ninja rust python), or on
GitHub's macOS runners (.github/workflows/ios.yml). iOS lets an app run no code it did not bring, so the game's code is
lifted and compiled HERE, on the build machine, from your own dump; the app then holds code made from your game and is
for you only: keep it in a private repository, never in a public release. The game's data (romfs/) is not in the app:
it goes to the app's folder on the phone (docs/IOS.md).

--dump <folder>: the ExeFS of your own Bayonetta 3 (Update 1.2.0): a folder with exefs/ (main, sdk, subsdk0, plain NSO
files, as `wtbuild extract` writes them), or those files themselves. Optional beside it: romfs/ui_000.pkz, from which the
PC settings rows of the game's Options screen (not used yet: `wtbuild text` runs the game to decode it).
--check: no dump: the whole build on the stand-in modules of tools/wtbuild/testdata/fake_main (no game or sdk code),
as `wtbuild smoke` does on a PC: the runtime, the iOS host and a lifted stand-in compiled for iOS and linked into an app
(build/ios/check/WitchTime.app, never packaged), so every symbol must resolve.

Steps (each skipped when its output is there and up to date):
  deps     SDL3 (patched: tools/ios/patch_sdl_ios.py), Vulkan-Headers, MoltenVK, glslang + SPIRV-Tools, libopus,
           FFmpeg (decoders and demuxers, LGPL), all static for arm64 iOS                          -> build/ios/deps
  game     wtbuild: nso2elf, tables, lift, compile --target ios                                     -> build/obj_ios
  runtime  the runtime (wtbuild's HOST_SOURCES), runtime/ios, the tables, game_shim_eh.c for iOS     -> build/ios/obj
  app      one program: link, bundle (main.elf and sdk.elf in game/), ad hoc signature, .ipa       -> build/ios/WitchTime.ipa

What differs from macOS (wtbuild link.rs build_runtime_macos): there libwitchtime.dylib and game.dylib are two
libraries that find each other's symbols at load time; an iOS app is one program, so they are linked together, and the
few functions both define (game_shim.c's forwarders to the host, which game.dylib needs and the host has) are renamed in
game_shim_eh.c's copy (GAME_SHIM_RENAMES).
"""
import concurrent.futures
import glob
import hashlib
import os
import plistlib
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
IOS_MIN = '16.0'
BUILD = os.path.join(REPO, 'build', 'ios')
DEPS = os.environ.get('WT_IOS_DEPS') or os.path.join(BUILD, 'deps')
BUNDLE_ID = os.environ.get('WT_BUNDLE_ID', 'io.github.ajellia81cmd.witchtime')
APP = 'WitchTime'
VERSION = os.environ.get('WT_IOS_VERSION', '0.1.0')
PINS = {
    'sdl': ('https://github.com/libsdl-org/SDL.git', 'release-3.4.16'),          # the DOAXBV / SMO iOS ports' SDL (the rumble patch is made for it)
    'vulkan_headers': ('https://github.com/KhronosGroup/Vulkan-Headers.git', 'vulkan-sdk-1.4.341.0'),     # release.yml VULKAN_HEADERS_TAG
    'moltenvk': ('https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-ios.tar', 'v1.4.2'),
    'glslang': ('https://github.com/KhronosGroup/glslang.git', '16.6.0'),         # release.yml GLSLANG_TAG
    'opus': ('https://github.com/xiph/opus.git', 'v1.5.2'),                       # release.yml OPUS_TAG
    'ffmpeg': ('https://github.com/FFmpeg/FFmpeg.git', 'n7.1.5'),                 # release.yml FFMPEG_TAG
}
FRAMEWORKS = ['Metal', 'QuartzCore', 'IOSurface', 'UIKit', 'Foundation', 'CoreGraphics', 'GameController', 'CoreHaptics',
              'AVFoundation', 'CoreMedia', 'CoreVideo', 'CoreMotion', 'AudioToolbox', 'CoreAudio', 'UniformTypeIdentifiers',
              'IOKit', 'CoreBluetooth', 'Security', 'VideoToolbox', 'CoreFoundation', 'BackgroundTasks']
# game_shim.c (inside game_shim_eh.c) forwards these to the host through pointers, for a game library that cannot see
# the host; in one program the host's own are the ones, so the forwarders get other names
GAME_SHIM_RENAMES = ['call_indirect', 'host_import', 'guest_trap', 'guest_unimpl', 'guest_svc', 'stx_diag', 'nro_catch_call']


def log(*a):
    print(*a, flush=True)


def run(cmd, cwd=None, env=None, check=True):
    log('  $ ' + ' '.join(str(c) for c in cmd)[:400])
    r = subprocess.run([str(c) for c in cmd], cwd=cwd, env=env)
    if check and r.returncode:
        sys.exit('build_ios: failed (%d): %s' % (r.returncode, ' '.join(str(c) for c in cmd)[:200]))
    return r.returncode


def out(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout.strip()


def sdk():
    return out(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'])


def clang(cxx=False):
    return out(['xcrun', '--sdk', 'iphoneos', '-f', 'clang++' if cxx else 'clang'])


def target_flags():
    return ['-target', 'arm64-apple-ios' + IOS_MIN, '-isysroot', sdk()]


def clone(name, dst):
    url, tag = PINS[name]
    if not os.path.isdir(os.path.join(dst, '.git')):
        run(['git', 'clone', '-q', '--depth', '1', '--branch', tag, url, dst])
    return dst


def cmake_ios(src, bld, prefix, *defs):
    run(['cmake', '-S', src, '-B', bld, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_SYSTEM_NAME=iOS',
         '-DCMAKE_OSX_ARCHITECTURES=arm64', '-DCMAKE_OSX_DEPLOYMENT_TARGET=' + IOS_MIN, '-DBUILD_SHARED_LIBS=OFF',
         '-DCMAKE_INSTALL_PREFIX=' + prefix, '-DCMAKE_INSTALL_LIBDIR=lib'] + list(defs))
    run(['cmake', '--build', bld, '-j', str(os.cpu_count() or 4)])
    run(['cmake', '--install', bld])


# ---------------------------------------------------------------- deps
def step_deps():
    src = os.path.join(DEPS, 'src')
    os.makedirs(src, exist_ok=True)
    # SDL3, patched for iOS (native pixels; the MFi rumble: no stutter at the first rumble, rumble again after the background)
    if not os.path.exists(os.path.join(DEPS, 'sdl3', 'lib', 'libSDL3.a')):
        s = clone('sdl', os.path.join(src, 'SDL'))
        run([sys.executable, os.path.join(HERE, 'patch_sdl_ios.py'), s])
        cmake_ios(s, os.path.join(src, 'SDL-build'), os.path.join(DEPS, 'sdl3'), '-DSDL_SHARED=OFF', '-DSDL_STATIC=ON',
                  '-DSDL_TEST_LIBRARY=OFF', '-DSDL_EXAMPLES=OFF', '-DSDL_TESTS=OFF')
        shutil.copy(os.path.join(s, 'LICENSE.txt'), os.path.join(DEPS, 'sdl3', 'LICENSE.txt'))
    clone('vulkan_headers', os.path.join(src, 'Vulkan-Headers'))
    # MoltenVK: the release's static library for iOS devices (an iOS app loads no Vulkan driver: it is linked in)
    mvk = os.path.join(DEPS, 'moltenvk', 'libMoltenVK.a')
    if not os.path.exists(mvk):
        url, tag = PINS['moltenvk']
        tmp = os.path.join(src, 'moltenvk-' + tag)
        os.makedirs(tmp, exist_ok=True)
        tar = None
        for asset in ('MoltenVK-ios.tar', 'MoltenVK-all.tar'):
            t = os.path.join(tmp, asset)
            if os.path.exists(t) or run(['curl', '-fsSL', '--retry', '3', '-o', t, url.rsplit('/', 1)[0] + '/' + asset], check=False) == 0:
                tar = t
                break
        if not tar:
            sys.exit('build_ios: MoltenVK %s could not be downloaded' % tag)
        run(['tar', '-xf', tar, '-C', tmp])
        found = [p for p in glob.glob(os.path.join(tmp, '**', 'libMoltenVK.a'), recursive=True)
                 if 'ios-arm64' in p and 'simulator' not in p]
        if not found:
            sys.exit('build_ios: no static ios-arm64 libMoltenVK.a in the MoltenVK release')
        os.makedirs(os.path.dirname(mvk), exist_ok=True)
        shutil.copy(found[0], mvk)
        lic = glob.glob(os.path.join(tmp, '**', 'LICENSE'), recursive=True)
        if lic:
            shutil.copy(lic[0], os.path.join(DEPS, 'moltenvk', 'LICENSE'))
    # glslang with SPIRV-Tools' optimizer (vk_glslang_shim.c uses it on Apple: the shaders MoltenVK translates run faster)
    if not glob.glob(os.path.join(DEPS, 'glslang', 'lib', 'libglslang.a')):
        s = clone('glslang', os.path.join(src, 'glslang'))
        if not os.path.isdir(os.path.join(s, 'External', 'spirv-tools')):
            run([sys.executable, 'update_glslang_sources.py'], cwd=s)
        cmake_ios(s, os.path.join(src, 'glslang-build'), os.path.join(DEPS, 'glslang'), '-DENABLE_OPT=ON', '-DGLSLANG_TESTS=OFF',
                  '-DENABLE_GLSLANG_BINARIES=OFF', '-DSPIRV_SKIP_EXECUTABLES=ON', '-DSPIRV_SKIP_TESTS=ON', '-DSKIP_SPIRV_TOOLS_INSTALL=OFF')
        shutil.copy(os.path.join(s, 'LICENSE.txt'), os.path.join(DEPS, 'glslang', 'LICENSE.txt'))
    # libopus: the game's Opus streams (nnaudio.c opens "libopus-0.dll", which is the app itself on iOS)
    if not os.path.exists(os.path.join(DEPS, 'opus', 'lib', 'libopus.a')):
        s = clone('opus', os.path.join(src, 'opus'))
        cmake_ios(s, os.path.join(src, 'opus-build'), os.path.join(DEPS, 'opus'), '-DOPUS_BUILD_PROGRAMS=OFF', '-DOPUS_BUILD_TESTING=OFF')
        shutil.copy(os.path.join(s, 'COPYING'), os.path.join(DEPS, 'opus', 'COPYING'))
    # FFmpeg for the movies: as release.yml (LGPL, decoders and demuxers only), static, cross-compiled for arm64 iOS
    if not os.path.exists(os.path.join(DEPS, 'ffmpeg', 'lib', 'libavcodec.a')):
        s = clone('ffmpeg', os.path.join(src, 'FFmpeg'))
        cc = clang()
        flags = ' '.join(target_flags())
        run(['./configure', '--prefix=' + os.path.join(DEPS, 'ffmpeg'), '--enable-cross-compile', '--target-os=darwin', '--arch=aarch64',
             '--cc=' + cc, '--extra-cflags=' + flags, '--extra-ldflags=' + flags, '--enable-static', '--disable-shared',
             '--enable-pic', '--disable-autodetect', '--disable-programs', '--disable-doc', '--disable-avdevice', '--disable-avfilter',
             '--disable-network', '--disable-encoders', '--disable-muxers', '--disable-debug'], cwd=s)
        run(['make', '-j', str(os.cpu_count() or 4)], cwd=s)
        run(['make', 'install'], cwd=s)
        shutil.copy(os.path.join(s, 'COPYING.LGPLv2.1'), os.path.join(DEPS, 'ffmpeg', 'COPYING.LGPLv2.1'))
    log('deps: SDL3 %s, Vulkan-Headers %s, MoltenVK %s, glslang %s, opus %s, FFmpeg %s'
        % tuple(PINS[k][1] for k in ('sdl', 'vulkan_headers', 'moltenvk', 'glslang', 'opus', 'ffmpeg')))


# ---------------------------------------------------------------- game
def wtbuild():
    exe = os.path.join(REPO, 'tools', 'wtbuild', 'target', 'release', 'wtbuild')
    run(['cargo', 'build', '--release', '--quiet', '--manifest-path', os.path.join(REPO, 'tools', 'wtbuild', 'Cargo.toml')])
    return exe


def exefs_of(dump):
    for d in (os.path.join(dump, 'exefs'), dump):
        if all(os.path.isfile(os.path.join(d, n)) for n in ('main', 'sdk')):
            return d
    sys.exit('build_ios: %s has no exefs/ with main and sdk (plain NSO files, as `wtbuild extract` writes them; docs/IOS.md)' % dump)


def check_repo():
    """--check: a copy of the repository's runtime/ and lifter/ (with the stand-ins' sdk roots) in build/ios/check/repo,
    so runtime/gen and build/ of the stand-ins never mix with a real build's (as wtbuild smoke)"""
    repo = os.path.join(BUILD, 'check', 'repo')
    shutil.rmtree(repo, ignore_errors=True)
    shutil.copytree(os.path.join(REPO, 'runtime'), os.path.join(repo, 'runtime'), ignore=shutil.ignore_patterns('gen'))
    os.makedirs(os.path.join(repo, 'runtime', 'gen'))
    os.makedirs(os.path.join(repo, 'lifter'))
    os.makedirs(os.path.join(repo, 'targets', 'exefs'))
    fake = os.path.join(REPO, 'tools', 'wtbuild', 'testdata', 'fake_main')
    shutil.copy(os.path.join(REPO, 'lifter', 'sdklift_install.txt'), os.path.join(repo, 'lifter'))
    shutil.copy(os.path.join(fake, 'roots.txt'), os.path.join(repo, 'lifter', 'sdklift_roots.txt'))
    shutil.copy(os.path.join(fake, 'main.nso'), os.path.join(repo, 'targets', 'exefs', 'main'))
    shutil.copy(os.path.join(fake, 'sdk.nso'), os.path.join(repo, 'targets', 'exefs', 'sdk'))
    return repo


# nvn_sdk.c's sdk addresses the stand-in sdk has no counterpart of (wtbuild smoke.rs SDKA)
SDKA = ['nvnTextureBuilderGetRawStorageClass', 'nvnTextureBuilderGetSparseTileLayout', 'nvnTextureBuilderGetStorageAlignment',
        'nvnTextureBuilderGetStorageClass', 'nvnTextureBuilderGetStorageSize', 'nvnTextureGetRawStorageClass',
        'nvnTextureGetSparseTileLayout', 'nvnTextureGetStorageClass', 'nvnTextureGetStorageSize', 'chip_descriptor',
        'format_count', 'format_table', 'texture_layout', 'vt_hal_gm200', 'vt_nvgpu_device']


def restamp(obj):
    """Objects restored from the lift cache (a tar) have times other than the ones wtbuild's _stamps.json recorded (it
    compares them to the nanosecond), so every file was compiled again (33 min). An object still beside its stamp gets
    the stamp's time back; a changed C source is still caught by wtbuild (its size, time and SHA-256)."""
    p = os.path.join(obj, '_stamps.json')
    if not os.path.exists(p):
        return
    import json
    st = json.load(open(p))
    n = 0
    for name, s in st.items():
        o = os.path.join(obj, name[:-2] + '.obj')
        if isinstance(s, dict) and os.path.exists(o) and s.get('obj'):
            t = int(s['obj'])
            os.utime(o, ns=(t, t))
            n += 1
    log('game: %d compiled objects kept from the cache' % n)


def step_game(repo, dump, jobs, check):
    wt = wtbuild()
    exefs = os.path.join(repo, 'targets', 'exefs')
    os.makedirs(exefs, exist_ok=True)
    if not check:
        src = exefs_of(dump)
        for n in os.listdir(src):
            if os.path.isfile(os.path.join(src, n)):
                shutil.copy2(os.path.join(src, n), os.path.join(exefs, n))
    names = ['main'] if check else [n for n in ('main', 'sdk', 'subsdk0') if os.path.exists(os.path.join(exefs, n))]
    for n in names:
        run([wt, 'nso2elf', os.path.join(exefs, n), os.path.join(exefs, n + '.elf')])
    run([wt, 'tables', repo])
    if check:
        addrs = os.path.join(repo, 'runtime', 'gen', 'nvn_sdk_addrs.h')
        h = open(addrs).read()
        h += ''.join('#define SDKA_%s 0x10000ull  /* build_ios --check */\n' % n for n in SDKA if '#define SDKA_%s ' % n not in h)
        open(addrs, 'w').write(h)
    lift = [wt, 'lift', os.path.join(exefs, 'main.elf'), os.path.join(repo, 'build', 'gen_eh')] + (['--no-patches'] if check else [])
    key = hashlib.sha256(open(os.path.join(exefs, 'main.elf'), 'rb').read() + ' '.join(lift[3:]).encode()).hexdigest()[:16]
    stamp = os.path.join(repo, 'build', 'gen_eh', '.ios_lift_key')
    if not (os.path.exists(stamp) and open(stamp).read().strip() == key):
        run(lift)
        open(stamp, 'w').write(key)
    else:
        log('game: the lift is up to date (%s)' % key)
    env = dict(os.environ, LLVM_ROOT=os.path.dirname(os.path.dirname(clang())))
    restamp(os.path.join(repo, 'build', 'obj_ios'))
    run([wt, 'compile', '--target', 'ios', '--jobs', str(jobs), '--repo', repo], env=env)
    # (wtbuild text, the PC settings rows' text in the game's languages, decodes ui_000.pkz with the game's own Kraken
    # decoder by running the game: not on the build machine. The rows keep their English labels on iOS for now.)


# ---------------------------------------------------------------- runtime
def host_sources():
    """wtbuild's HOST_SOURCES + RL_ACH_SOURCES (src/link.rs), read from there so the lists never part"""
    text = open(os.path.join(REPO, 'tools', 'wtbuild', 'src', 'link.rs')).read()
    out_ = []
    for name in ('HOST_SOURCES', 'RL_ACH_SOURCES'):
        m = re.search(r'const %s: &\[&str\] = &\[(.*?)\];' % name, text, re.S)
        if not m:
            sys.exit('build_ios: %s not found in tools/wtbuild/src/link.rs' % name)
        out_ += re.findall(r'"([^"]+)"', m.group(1))
    tables = re.findall(r'"([^"]+)"', re.search(r'pub const TABLE_SOURCES: &\[&str\] = &\[(.*?)\];', text, re.S).group(1))
    return out_ + ['plat_posix.c', 'posix/gl_android.c', 'vk_glslang_shim.c', 'ios/wt_ios.m'], tables


def deps_inc():
    d = DEPS
    return ['-I', os.path.join(d, 'sdl3', 'include'), '-I', os.path.join(d, 'src', 'Vulkan-Headers', 'include'),
            '-I', os.path.join(d, 'glslang', 'include'), '-I', os.path.join(d, 'ffmpeg', 'include'), '-I', os.path.join(d, 'opus', 'include')]


def compile_one(job):
    cmd, src, obj = job
    r = subprocess.run(cmd + ['-c', src, '-o', obj], capture_output=True, text=True)
    return src, r.returncode, r.stdout + r.stderr


def step_runtime(repo, jobs):
    rt = os.path.join(repo, 'runtime')
    gen = os.path.join(repo, 'runtime', 'gen')
    obj_dir = os.path.join(BUILD, 'obj', 'check' if repo != REPO else 'app')
    os.makedirs(obj_dir, exist_ok=True)
    cc = clang()
    host, tables = host_sources()
    base = target_flags() + ['-O1', '-g', '-Wno-everything', '-fno-strict-aliasing', '-DWT_IOS=1',
                             '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=0', '-ffunction-sections']
    # (-D_FORTIFY_SOURCE=0: the iOS SDK turns on Darwin's checked string functions, which end the app when a size passed is
    # larger than its buffer even if what is written fits; the runtime was written without them: the SMO iOS port's finding)
    # the host: as wtbuild's build_runtime for macOS (runtime/split in place of the player's tables)
    # sdklift_install.h (from lifter/sdklift_install.txt, written by the tables step) in a folder of its own, as wtbuild's
    # install_inc: the rest of runtime/gen is the player's tables, which the host sees through runtime/split
    inc = os.path.join(obj_dir, 'inc')
    os.makedirs(inc, exist_ok=True)
    shutil.copy(os.path.join(gen, 'sdklift_install.h'), inc)
    hflags = base + ['-I', os.path.join(rt, 'posix'), '-I', os.path.join(rt, 'macos'), '-I', inc]
    for d in ('split', '', 'gen_static', 'third_party/rl_achievements/include', 'third_party/rl_achievements/third_party/cjson',
              'third_party/rl_achievements/third_party/rcheevos/include', 'third_party/rl_achievements/third_party/rcheevos/src'):
        hflags += ['-I', os.path.join(rt, d)]
    hflags += deps_inc() + ['-DRC_DISABLE_LUA', '-D_GNU_SOURCE', '-fPIC', '-D__declspec(x)=', '-D__stdcall=', '-D__cdecl=',
                            '-Dfn_table=(*game_fn_table_p)', '-Dfn_table_count=(*game_fn_table_count_p)',
                            '-Ddyn_syms=(*game_dyn_syms_p)', '-Ddyn_sym_count=(*game_dyn_sym_count_p)',
                            '-Werror=implicit-function-declaration', '-Werror=incompatible-function-pointer-types', '-Werror=int-conversion']
    if os.environ.get('WT_VERSION'):
        hflags.append('-DWT_VERSION="%s"' % os.environ['WT_VERSION'])
    # the player's tables and game_shim_eh.c: as wtbuild's link step (freestanding headers), with the forwarders renamed
    tflags = target_flags() + ['-O1', '-g', '-Wno-everything', '-fno-strict-aliasing', '-fPIC', '-D__declspec(x)=', '-DWT_IOS=1',
                               '-nostdlibinc', '-isystem', os.path.join(rt, 'freestanding'), '-I', rt, '-I', gen]
    sflags = target_flags() + ['-O1', '-w', '-fPIC', '-D__declspec(x)=', '-DWT_IOS=1', '-I', rt] + \
        ['-D%s=game_shim_fwd_%s' % (n, n) for n in GAME_SHIM_RENAMES]
    todo, objs = [], []
    for n in host:
        src = os.path.join(rt, n)
        obj = os.path.join(obj_dir, 'h_' + n.replace('/', '_').rsplit('.', 1)[0] + '.o')
        flags = hflags + (['-fobjc-arc', '-fmodules'] if src.endswith('.m') else [])
        todo.append(([cc] + flags, src, obj))
    for n in tables:
        src = os.path.join(gen, n[4:]) if n.startswith('gen/') else os.path.join(rt, n)
        todo.append(([cc] + tflags, src, os.path.join(obj_dir, 't_' + os.path.basename(n).rsplit('.', 1)[0] + '.o')))
    todo.append(([cc] + sflags, os.path.join(rt, 'game_shim_eh.c'), os.path.join(obj_dir, 's_game_shim_eh.o')))
    objs = [j[2] for j in todo]
    t0 = time.time()
    failed = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        for src, code, text in pool.map(compile_one, todo):
            if code:
                failed.append(src)
                log('FAILED %s\n%s' % (os.path.relpath(src, rt), text[-6000:]))
    log('runtime: %d files compiled for iOS in %.0f s, %d failed' % (len(todo), time.time() - t0, len(failed)))
    if failed:
        sys.exit('build_ios: the runtime did not compile for iOS')
    return objs


# ---------------------------------------------------------------- app
def dep_libs():
    d = DEPS
    libs = [os.path.join(d, 'sdl3', 'lib', 'libSDL3.a'), os.path.join(d, 'moltenvk', 'libMoltenVK.a'), os.path.join(d, 'opus', 'lib', 'libopus.a')]
    libs += sorted(glob.glob(os.path.join(d, 'glslang', 'lib', '*.a')))
    libs += [os.path.join(d, 'ffmpeg', 'lib', 'lib%s.a' % n) for n in ('avformat', 'avcodec', 'swscale', 'swresample', 'avutil')]
    return libs


def game_only_standins(repo, obj_dir):
    """--check: the game functions game_shim_eh.c calls (`void f_71...(Ctx *c);`), which the stand-in main has not: empty
    ones, as wtbuild smoke links on macOS"""
    shim = open(os.path.join(repo, 'runtime', 'game_shim_eh.c')).read()
    names = sorted(set(re.findall(r'^(?:B3_FN )?void (f_71[0-9a-f]+)\(Ctx \*c\);', shim, re.M)))
    c = os.path.join(obj_dir, 'standin.c')
    open(c, 'w').write('typedef struct Ctx Ctx;\n' + ''.join('void %s(Ctx *c) { (void)c; }\n' % n for n in names))
    o = os.path.join(obj_dir, 'standin.o')
    run([clang()] + target_flags() + ['-c', c, '-o', o])
    return [o]


def step_app(repo, host_objs, check):
    game = sorted(glob.glob(os.path.join(repo, 'build', 'obj_ios', '*.obj')))
    if not game:
        sys.exit('build_ios: no lifted objects in %s/build/obj_ios: run the game step first' % repo)
    base = os.path.join(BUILD, 'check') if check else BUILD
    payload = os.path.join(base, 'Payload')
    app = os.path.join(payload, APP + '.app')
    shutil.rmtree(payload, ignore_errors=True)
    os.makedirs(app)
    exe = os.path.join(app, APP)
    extra = game_only_standins(repo, os.path.dirname(host_objs[0])) if check else []
    rsp = os.path.join(base, 'link.rsp')
    with open(rsp, 'w') as f:
        f.write('\n'.join('"%s"' % p for p in host_objs + extra + game))
    cmd = [clang(cxx=True)] + target_flags() + ['-o', exe, '@' + rsp] + dep_libs() + \
        sum([['-framework', fw] for fw in FRAMEWORKS], []) + \
        ['-lc++', '-lz', '-lbz2', '-liconv', '-Wl,-dead_strip', '-Wl,-export_dynamic',
         # SDL, the renderer and GetProcAddress (plat_posix.c: the "libraries" are the program) look these up by name
         '-Wl,-u,_vkGetInstanceProcAddr', '-Wl,-u,_vkEnumerateInstanceExtensionProperties', '-Wl,-u,_vkCreateInstance',
         '-Wl,-u,_wt_glsl_to_spirv', '-Wl,-u,_wt_spirv_free', '-Wl,-u,_opus_decoder_get_size', '-Wl,-u,_opus_decoder_init',
         '-Wl,-u,_opus_decode', '-Wl,-u,_game_eh_bind',
         '-Wl,-map,' + os.path.join(base, APP + '.map')]
    t0 = time.time()
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        missing = sorted(set(re.findall(r'^\s*"(_[^"]+)", referenced from:', r.stderr, re.M)))
        dups = sorted(set(re.findall(r"duplicate symbol '([^']+)'", r.stderr)))
        for m in missing:
            log('  MISSING ' + m)
        for d in dups:
            log('  DUPLICATE ' + d)
        log(r.stderr[-12000:])
        sys.exit('build_ios: the app did not link (%d missing, %d duplicate symbols)' % (len(missing), len(dups)))
    log('linked %s: %.0f MB in %.0f s' % (exe, os.path.getsize(exe) / 2 ** 20, time.time() - t0))
    with open(os.path.join(REPO, 'packaging', 'ios', 'Info.plist'), 'rb') as f:
        info = plistlib.load(f)
    # wt_ios.m: the first start's shaders in the background (iOS 26). The ".bgtask." part is what LiveContainer's fix for
    # background task identifiers maps to its own (as SMO-iOS); the audio mode: the silent sound that keeps the app running
    info['BGTaskSchedulerPermittedIdentifiers'] = [BUNDLE_ID + '.bgtask.shaderprep']
    info['UIBackgroundModes'] = ['audio', 'processing']
    info.update({'CFBundleIdentifier': BUNDLE_ID, 'CFBundleExecutable': APP, 'CFBundleShortVersionString': VERSION,
                 'CFBundleVersion': VERSION, 'MinimumOSVersion': IOS_MIN})
    with open(os.path.join(app, 'Info.plist'), 'wb') as f:
        plistlib.dump(info, f)
    icon = os.environ.get('WT_ICON') or os.path.join(REPO, 'packaging', 'ios', 'icon.png')
    if os.path.exists(icon):
        for size, name in ((120, 'AppIcon60x60@2x.png'), (180, 'AppIcon60x60@3x.png')):
            run(['sips', '-s', 'format', 'png', '-z', str(size), str(size), icon, '--out', os.path.join(app, name)])
    gdir = os.path.join(app, 'game')                      # main.elf and sdk.elf: the runtime maps their data (boot.c, hostrt.c)
    os.makedirs(gdir)
    exefs = os.path.join(repo, 'targets', 'exefs')
    for n in ('main.elf', 'sdk.elf', 'subsdk0.elf', 'main.npdm'):      # main.npdm: the main thread's stack size (boot.c)
        if os.path.exists(os.path.join(exefs, n)):
            shutil.copy(os.path.join(exefs, n), gdir)
    if os.path.isdir(os.path.join(BUILD, 'mods')) and not check:
        shutil.copytree(os.path.join(BUILD, 'mods'), os.path.join(app, 'mods'))
    lic = os.path.join(app, 'licenses')
    os.makedirs(lic)
    shutil.copy(os.path.join(REPO, 'LICENSE'), os.path.join(lic, 'WitchTime_GPL-3.0.txt'))
    for name, path in (('SDL3_zlib.txt', os.path.join(DEPS, 'sdl3', 'LICENSE.txt')), ('MoltenVK_Apache-2.0.txt', os.path.join(DEPS, 'moltenvk', 'LICENSE')),
                       ('glslang.txt', os.path.join(DEPS, 'glslang', 'LICENSE.txt')), ('Opus.txt', os.path.join(DEPS, 'opus', 'COPYING')),
                       ('FFmpeg_LGPL-2.1.txt', os.path.join(DEPS, 'ffmpeg', 'COPYING.LGPLv2.1'))):
        if os.path.exists(path):
            shutil.copy(path, os.path.join(lic, name))
    if check:
        log('check: the app links for arm64 iOS (%s); not packaged' % app)
        return
    ent = os.path.join(REPO, 'packaging', 'ios', 'WitchTime.entitlements')
    run(['codesign', '--force', '--sign', '-', '--timestamp=none', '--entitlements', ent, app], check=False)
    ipa = os.path.join(BUILD, APP + '.ipa')
    if os.path.exists(ipa):
        os.remove(ipa)
    run(['zip', '-qry', ipa, 'Payload'], cwd=BUILD)
    log('Done: %s (%.0f MB). It holds code made from your own game: keep it to yourself (a private repository).' % (ipa, os.path.getsize(ipa) / 2 ** 20))


def main():
    args = sys.argv[1:]
    check = '--check' in args
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else max(1, os.cpu_count() or 4)
    dump = os.path.abspath(args[args.index('--dump') + 1]) if '--dump' in args else os.path.join(REPO, 'build', 'dump')
    steps = args[args.index('--steps') + 1].split(',') if '--steps' in args else ['deps', 'game', 'runtime', 'app']
    os.makedirs(BUILD, exist_ok=True)
    repo = check_repo() if check and 'game' in steps else (os.path.join(BUILD, 'check', 'repo') if check else REPO)
    host = None
    for s in steps:
        log('== %s' % s)
        if s == 'deps':
            step_deps()
        elif s == 'game':
            step_game(repo, None if check else dump, jobs, check)
        elif s == 'runtime':
            host = step_runtime(repo, jobs)
        elif s == 'app':
            step_app(repo, host if host is not None else step_runtime(repo, jobs), check)
        else:
            sys.exit('build_ios: unknown step %s' % s)
    if check:
        log('Check passed: the runtime, the iOS host and a lifted stand-in build and link for arm64 iOS.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
