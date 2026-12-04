# iOS 포팅 (iPhone / iPad)

*베요네타 3* (업데이트 1.2.0)를 iPhone에서 네이티브로 실행해요. [Witch Time](https://github.com/Zexyen/Witch-Time)
(GPL-3.0, PC용 정적 리컴파일)의 런타임을 그대로 쓰고, Vulkan 렌더러는 MoltenVK를 거쳐 Metal로 돌아가요. 서명하지 않은
`WitchTime.ipa`를 만들어서 **LiveContainer**로 바로 설치할 수 있어요. JIT는 필요 없어요.

> 실험 단계예요. 아직 실제 기기에서 확인하지 않았어요.

> 이 저장소에는 **게임 데이터, 게임 코드, 키가 없어요.** 본인 스위치에서 직접 덤프한 게임과 키가 필요해요.

## 안드로이드판과 다른 점: 게임 코드는 빌드할 때 들어가요

Witch Time 안드로이드판은 게임 코드를 폰에서 그대로 실행하지만, iOS 앱은 자기가 가져오지 않은 코드를 실행할 수 없어요.
그래서 게임 코드를 C로 바꾸고 컴파일하는 일(lift)을 **GitHub의 macOS 서버**(또는 본인 Mac)에서 하고, 그 결과를 앱에 넣어요.
그래서 만든 앱에는 본인 게임에서 나온 코드가 들어 있어요. **공개된 곳에 올리면 안 돼요.** 게임의 나머지 파일(RomFS: 그래픽,
소리, 영상, 약 15GB)은 앱에 넣지 않고 폰에 따로 넣어요.

## 준비물

- **베요네타 3 기본판 + 업데이트 1.2.0**: NSP / XCI (또는 합친 파일)
- 본인 스위치의 **`prod.keys`**
- PC(Windows / macOS / Linux): 게임에서 파일을 뽑을 때 **한 번만** 써요. 나머지는 전부 폰에서 해요.
- iPhone에 **LiveContainer**

## 1. PC에서 게임 파일 뽑기 (한 번만)

[Witch Time 릴리스](https://github.com/Zexyen/Witch-Time/releases)에서 PC용을 받아 압축을 풀면 `wtbuild`가 들어 있어요.

```bash
# Windows는 build\wtbuild.exe, Linux / macOS는 build/wtbuild
build/wtbuild extract <기본판.nsp|.xci> <업데이트-1.2.0.nsp> --keys <prod.keys> --out dump
```

`dump` 폴더에 `exefs/`(게임 코드, 수십 MB)와 `romfs/`(게임 데이터, 약 15GB)가 생겨요.

1. **`dump.zip` 만들기**: 아래 두 가지만 넣어서 zip으로 묶어요. 키와 NSP는 넣지 않아요.
   ```
   dump.zip
     exefs/          (폴더 통째로: main, sdk, subsdk0, rtld, main.npdm)
     romfs/ui_000.pkz  (선택: 게임 옵션 화면의 PC 설정 항목을 한국어 등 게임 언어로 표시)
   ```
2. **`romfs` 폴더는 아이폰으로 옮길 준비**를 해요(3단계에서 넣어요). 크기가 커서 케이블로 옮기는 게 빨라요.

## 2. GitHub에서 빌드 (폰에서)

이 저장소(`Witch-Time-iOS`)에는 소스 코드만 있어서 공개해도 돼요. 게임에서 나온 것은 전부 **비공개 저장소
`Witch-Time-iOS-private`**에만 둬요. 아래는 모두 폰의 Safari(github.com)에서 할 수 있어요. 메뉴가 안 보이면 주소창의
**ᴀA → 데스크톱 웹사이트 요청**을 눌러요.

1. **덤프 올리기 (한 번만)**: `Witch-Time-iOS-private` → **Releases → Draft a new release**
   - Tag: **`dump`** (Create new tag), Title: 아무거나
   - `dump.zip`을 첨부하고 **Publish release**를 눌러요.
   - 앱 아이콘을 바꾸고 싶으면 같은 릴리스에 `icon.png`(정사각형)를 함께 올려요.
2. **토큰 (한 번만)**: 프로필 → Settings → Developer settings → Fine-grained tokens에서 `Witch-Time-iOS-private`에만
   **Contents: Read and write** 권한으로 만든 토큰을, `Witch-Time-iOS` → Settings → Secrets and variables → Actions에
   **`PRIVATE_REPO_TOKEN`** 이름으로 넣어요.
3. **빌드**: `Witch-Time-iOS` → **Actions → iOS build → Run workflow**에서 mode를 **`ipa`**로 골라요.
   **runner**는 기본 `macos-15`(Apple Silicon)예요. 빌드가 "queued"에서 15분 넘게 안 움직이다가 취소되면(GitHub의 Apple Silicon 서버가
   모자랄 때) `macos-15-intel`로 다시 돌려요. 만들어지는 앱은 같아요.
   첫 빌드는 게임 코드를 lift하고 컴파일하느라 오래 걸려요(한 시간 이상). 결과는 비공개 저장소의 릴리스 `cache`에 저장돼서
   다음 빌드부터는 빨라요.
4. **받기**: `Witch-Time-iOS-private` → Releases → **`latest`**에서 `WitchTime.ipa`를 받아요(빌드할 때마다 바뀌어요).

`check`를 고르면(그리고 코드를 push할 때마다) 게임 파일 없이, 런타임과 iOS 코드가 가짜 모듈로 iOS용 앱까지 링크되는지만
확인해요.

Mac이 있으면 직접 빌드해도 돼요: Xcode(한 번 실행), `brew install cmake ninja rust`, 그다음
`python3 tools/ios/build_ios.py --dump <dump 폴더>`. 결과는 `build/ios/WitchTime.ipa`예요.

## 3. 설치와 게임 데이터 넣기

1. `WitchTime.ipa`를 파일 앱에 저장하고, LiveContainer에서 **+**를 눌러 추가해요.
2. 한 번 실행하면 "게임 데이터가 없어요" 안내가 떠요. 앱이 자기 폴더(`Documents`)에 `romfs`, `config`, `build` 폴더를 만들어요.
3. 1단계의 **`romfs` 폴더 안의 내용**(`.pkz` 파일들과 `movie` 폴더)을 앱의 `Documents/romfs`에 넣어요.
   - LiveContainer 안의 앱 폴더는 파일 앱에서 **나의 iPhone → LiveContainer → Data → Application → (앱의 폴더) → Documents**예요.
   - PC에서 옮길 때: Windows는 Apple Devices(또는 iTunes) **파일 공유**로 LiveContainer에 넣은 뒤 파일 앱에서 옮기고,
     Mac은 Finder에서 아이폰 → 파일 탭을 써요.
4. 앱으로 돌아오면 1초 안에 파일을 찾아서 게임이 시작돼요. 첫 실행은 셰이더를 준비하느라 몇 분 걸려요.

저장 데이터는 `Documents/build/userdata`, 설정은 `Documents/config`(`graphics.ini`, `controllers.ini`), 로그는
`Documents/log.txt`(직전 실행은 `log.prev.txt`)에 남아요. 문제가 생기면 이 로그를 보내 주세요.

## 기본 설정

스위치 원본(독 모드)과 같은 그림이 기본값이에요. 다만 아래 항목은 달라요.

- **화면에 꽉 차요(시야 확장).** 화면비가 폰 화면 그대로예요(`aspect_ratio = auto`, 아이폰 18 프로맥스는 약 2.17:1). 좌우로
  더 보여요. HUD는 Dynamic Island와 둥근 모서리를 피하도록 가운데 16:9 영역에 둬요(`hud_area = 16:9`).
- **해상도는 화면 픽셀 1:1이에요**(`resolution_scale = screen`: 화면 높이, 1320줄).
- **120fps예요**(`frame_rate = 120`). 앱이 ProMotion 120Hz를 요청해요. Frame rate를 60 이하로 바꾸면 화면도 60Hz로 고정해요
  (LiveContainer 안에서도요).
- **업스케일러 FSR 3.1 Quality**(`upscaler = fsr3_quality`): 장면을 작게 그리고 화면 해상도로 올려서 GPU 부하와 발열을 줄여요.
- 모델 디테일, 필름 그레인, 텍스처 필터링은 게임 그대로예요. HDR, BC7 변환, Discord는 꺼져 있어요.

**PC 설정 메뉴**(패드의 **가이드(홈) 버튼**, 또는 터치 화면 위 가운데 **≡** 버튼, 또는 패드의 + / − 동시에)에서 바꿀 수 있어요.
iPhone에서 의미 없는 항목(창 모드, 창 크기, 수직 동기화, HDR, 프레임 생성, 화면 맞춤, 서라운드, 키보드·마우스)은 숨겼고,
업스케일러는 FSR 3.1만, 버튼 표시는 키보드를 뺐어요. "Quit game"은 저장이 끝난 뒤 앱을 닫아요.

## 조작

- **터치**: 왼쪽 엄지가 닿는 곳에 생기는 스틱, 오른쪽 절반 드래그로 카메라, 스위치 배치의 A B X Y / L ZL R ZR / 십자키 / − +,
  RS(락온). 모두 화면의 안전 영역 안(Dynamic Island, 홈 인디케이터 밖)에 놓여요. 터치 컨트롤은 그 자체로 하나의 패드
  ("Witch Time touch controls")라서 `controllers.ini`로 다시 매핑할 수 있어요.
- `controllers.ini`의 `[general] touch_controls = auto`(기본: 패드가 없을 때만 보임) | `on` | `off`.
- **게임패드**: Backbone, DualSense, Xbox 등 iOS가 아는 패드. 연결하면 터치 컨트롤이 숨고 패드가 1P가 돼요.
  진동은 DOAXBV / SMO iOS 포트의 MFi 진동 패치를 써서 첫 진동이 끊기지 않고 백그라운드 뒤에도 살아 있어요.
- 가이드 버튼을 짧게, 길게 누를 때 iOS가 하는 일은 그대로 두고, iOS가 앱에 넘겨 준 입력만 메뉴를 열어요.

## 백그라운드

- 앱이 비활성(제어 센터, 앱 전환기)이나 백그라운드가 되면 게임을 멈추고, 렌더 스레드는 맡은 GPU 작업이 끝난 뒤 기다려요.
  iOS는 백그라운드에서 GPU 작업을 하는 앱을 끝내요.
- 멈춘 동안에는 게임에 화면 갱신 신호를 보내지 않아서, 돌아왔을 때 **빨리감기처럼 튀지 않고** 멈춘 곳에서 이어져요.
- 소리도 멈췄다가 돌아오면 다시 나와요.
- LiveContainer 안에서도 되도록 UIKit의 알림(UIApplication)을 직접 받아요.
- 발열 상태 변화와 메모리 경고는 로그에 남아요.

## 코드 구조

- `runtime/ios/wt_ios.m`: iOS 호스트. 폴더, 로그, 게임 주소 예약, 창, 120/60Hz, 백그라운드, 터치 컨트롤, 파일 확인.
- 런타임의 iOS 분기는 `WT_IOS`예요. 그 밖에는 macOS 경로(`__APPLE__`)를 그대로 써요(SDL3 창과 이벤트는 첫 스레드,
  MoltenVK, 파이버 전환, 게임 주소 예약). 고친 곳: `display.c`(이벤트·정지), `nvn_vk_draw.c`(렌더 스레드 정지),
  `plat_posix.c`(라이브러리 = 앱 자신, 프로그램 경로), `plat_audio_sdl.c`(소리 정지), `gfx_options.c`(기본값, `screen`),
  `pcmenu.c` / `options_row.c`(숨긴 항목, 기본값), `nnpl.c`(iOS 글꼴).
- `tools/wtbuild`: `--target ios`(lift된 코드를 arm64 iOS용으로 컴파일, `build/obj_ios`).
- `tools/ios/build_ios.py`: 빌드 전체. macOS판의 `libwitchtime.dylib` + `game.dylib`를 iOS에서는 한 프로그램으로 링크해요
  (`game_shim.c`의 전달 함수만 이름을 바꿔서). `patch_sdl_ios.py` + `sdl/mfi_rumble.m`: SDL3 iOS 패치(SMO / DOAXBV iOS 포트).
- `packaging/ios/`: `Info.plist`(`CADisableMinimumFrameDurationOnPhone`: 120Hz), 권한(`extended-virtual-addressing`,
  `increased-memory-limit`), 아이콘(Witch Time 안드로이드판 아이콘).

## 아직 안 되는 것, 확인할 것

- **실제 기기 확인 전이에요.**
- **게임 주소**: 게임은 콘솔 주소(0x71_0000_0000 ~ 0x75_8000_0000)에 놓여요. 오디세이 iOS 포트에서 확인한 빈 영역
  (0x70_0000_0000 위) 안이지만, 막혀 있으면 로그의 `ios: the game's addresses ... cannot be reserved` 아래에 빈 구간이 나와요.
- **프레임 생성**: 원본의 프레임 생성은 AMD / NVIDIA의 Windows 전용 DLL로 돌아가서 iOS에서는 못 써요. 자체 프레임 생성은
  다음 작업이에요.
- **옛 그림책(The Old Picture Book, 프로그램 1)**: 아직 iOS에서 열 수 없어요(PC판은 별도 프로그램으로 다시 시작해요).
- 2868×1320 / 120fps의 성능: 무거우면 PC 설정 메뉴에서 Upscaling을 Balanced / Performance로, 또는 Frame rate를 60으로 낮춰요.
