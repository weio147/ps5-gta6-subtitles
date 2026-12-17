# GameSub for PS5（0.3.8）

在 PS5 上为 GTA6 里游戏自己不出字幕的声音（路人闲聊、电台节目、歌词、警察对讲）显示中文字幕。

工作方式：读取系统的 Remote Play 混音（libSceAvcap2，和串流/录屏用的是同一路声音，**不碰游戏进程**），
送进 GameSub 识别引擎（Veyra-LocalizationPlus 的 GameSub，经 gtavi-radio-zh-android 移植），
认出是哪段音频、播到第几秒，再按时间轴取出对应的中文台词。

字幕显示有两种方式：

1. **电视画面上**（0.2.0 新增）：样式照 Veyra 的 GameSub 字幕（白字黑描边、「路人：」「电台：」彩色前缀、
   右侧歌词滚动栏、上方警情卡片），经 ps5-mvfg 的叠加层画到游戏画面上。
   - 用 **ps5-mvfg 改版**（基于官方 v0.9 的 `gamesub-v0.9` 分支，源码在本仓库 `ps5-mvfg-v09/` 子目录，
     魔改说明见 `ps5-mvfg-v09/native/m3b3/GAMESUB.md`）：各区域在 Veyra 的默认位置，可以同时显示。
   - 用 **原版 ps5-mvfg**：只能借用 GTA6-FM 的 FM 位置（512×1024 像素），字幕排成右侧一列，
     放不下时按 路人 > 电台 > 警情 > 歌词 的优先级整组舍去。
2. **系统通知**（第一版的方式）：没有 ps5-mvfg 时自动使用；画面字幕在显示时默认不再弹通知。

## 上机测试

1. **上传数据**：把 `dist\upload\gamesub\` 整个文件夹上传到 PS5 的 `/data/`（约 190 MB）：

   ```
   /data/gamesub/gamesub.ini
   /data/gamesub/fonts/       思源黑体（已裁剪到字幕用到的 9458 个字，3.6 MB）+ Roboto Condensed
   /data/gamesub/packs/radio/ music/ npc/
   ```

2. **警情（可选，约 2.1 GB）**：再把 `dist\upload-police\gamesub\` 上传到 `/data/`，
   结果是 `/data/gamesub/packs/police/` 下 6 个文件。不上传也没关系，插件会跳过警情。
3. **ps5-mvfg**：
   - 用改版：发送 `dist\mvfg-v09\auto-ps5-mvfg-v09-gamesub.elf`（自动启动器，会替换正在运行的官方自动启动器），
     或者关掉游戏后手动发送 `dist\mvfg-v09\ps5-mvfg-v09-gamesub.elf`。`/data/gamesub` 文件夹在游戏启动前存在即可
     （第 1 步已经有了）。想换回官方版：再发送一次官方的 `auto-mvfg120.elf`。
   - 用原版：第一次运行插件时它会建 `/data/gta6-fm` 文件夹；原版 ps5-mvfg 只在游戏启动时检查这个文件夹，
     所以**第一次要重启一次游戏**，之后就一直有效。
4. 启动 GTA6，进入游戏世界，从电脑发送 `dist\gamesub.elf` 到 9021 端口。
5. 出现通知「GameSub 字幕 0.3.8 已启动」，加载列表里有「警情」说明警情包也加载了。改版 ps5-mvfg 显示
   「FRAME GEN ON」之后，会出现通知「画面字幕已显示在电视上」。如果后面带「（ps5-mvfg 内存紧：动画已关，
   字幕优先）」，说明内存紧，用的是省内存模式（见下面“资源占用”）。
6. 开车听电台、在街上听路人、等警察对讲。**再发送一次同一个 ELF = 关闭**。
7. 把 `/data/gamesub/gamesub.log` 和 `/data/ps5-framegen-logs/ps5-worker.txt` 传回电脑。

## 日志怎么看

`gamesub.log`：

| 行 | 含义 |
|---|---|
| `overlay: on (target auto …)` | 画面字幕功能已开启 |
| `overlay: … asked ps5-mvfg for its pictures …` | 改版 ps5-mvfg 在，已申请图层（等插帧开启） |
| `overlay: … ps5-mvfg could not allocate memory for it when the game started …` | 游戏启动时改版 ps5-mvfg 要不到字幕内存，这局游戏用系统通知 |
| `overlay: GameSub layer at 0xebc5900 (N tiles …)` | 拿到改版 ps5-mvfg 的图层，每张画面 N 格（满档 96） |
| `overlay: ps5-mvfg gave N tiles a picture, fewer than its full 96 … lean …` | 省内存模式：不放动画、不加暗底，字幕优先 |
| `overlay: FM-radio slot at 0xebc5800 …` | 找到原版 ps5-mvfg 的 FM 位置（紧凑字幕列） |
| `overlay: … not set up …` | 两个都没有，并说明原因（例如游戏启动时文件夹还不存在） |
| `police: attached … / steps every 250 ms` | 警情包已加载 |
| `LOCK fg police #937777 '调度中心'` | 锁定到一条警情对讲 |
| `SUB …` | 显示的每一句字幕（中文 \| 原文） |
| `game memory: pictures written for 180 s without trouble (… MB) - crash guard removed` | 画面字幕正常运行 3 分钟，崩溃保护标记已删除 |
| `overlay: off - the last session of this build … ended while it wrote pictures …` | 同一版本上次写画面时主机崩溃：这次不开画面字幕（换新版本自动再试，或删掉 `/data/gamesub/layer-guard.txt`） |
| `stats …` | 每 10 秒：本插件 CPU（占一个核心的百分比）、识别耗时、音频读取、内存 |
| `overlay gs: pictures … tiles … MB copied in … writes (… ms) … waited … tiles needed max … (offered N)` | 每 10 秒：画了几张画面、往游戏内存写了多少、写入耗时、等 ps5-mvfg 的次数、一张画面最多要几格、ps5-mvfg 给了几格（带 `lean` 是省内存模式） |

`ps5-worker.txt`（ps5-mvfg 的日志）：改版在游戏启动时会有
`gamesub: pictures … N tiles each, … KiB of ordinary memory (not the GPU pool)`（要到了普通内存）
或 `gamesub: no memory for its pictures …`（要不到），
然后是 `gamesub: block at …`；插件连上后是 `gamesub: the payload is here`、`gamesub: the subtitle layer is on`、
`gamesub: picture N shown (…)`。原版用 FM 位置时是 `fm radio: picture N shown`。

## 资源占用（电脑上回放实测，PS5 上以日志为准）

- 识别：不开警情约占一个 PC 核心的 5%；开警情（250 ms 一次，警情每次 2 个相位，电台/路人仍 500 ms 一次）
  约 13–16%。PS5 的核心较慢，大约再乘 1.5–2。嫌高可以把 `police_step_ms` 改成 500（短句会漏掉更多）。
- 画面字幕：只在文字变化或动画时重画（最多 20 帧/秒），平均每张 3–10 ms；只写有变化的 128×128 块。
  字幕静止时不写任何东西。歌词滚动/均衡器动画时约 7 MB/s，`overlay_motion=0` 可关掉动画。
- 内存：数据包和警情包都是只读映射，读到哪页才占哪页；字体映射 3.6 MB；画面字幕自己的缓冲最多约 20–25 MB（暂存 7.5 MB + 已画好的矩形 + 各区域图片）。
- 改版 ps5-mvfg（只在 `/data/gamesub` 存在时）：游戏启动时在游戏进程里用 `aligned_alloc` 要两张画面缓冲
  （普通内存，和菜单内存不够时的退路一样），**不占插帧驱动的显存池**（显存池完整留给锐化/调色、FSR3）。
  游戏进程有约 8 GB flexible 内存，要这 15 MB 很宽裕。
  - 正常：每张 96 格，共 15 MB，各区域同时显示，有动画。
  - 内存紧（`g_gs_cap_tiles` 限格或要不到 96 格）：退到 48 格（共 7.5 MB），插件自动进入**省内存模式**：
    不放歌词滚动和均衡器动画、不加暗底、不画歌名框、歌词只显示当前一句；放不下时按 路人 > 电台 > 警情 > 歌词
    的优先级舍去，最长的一条双语字幕（42 格）也能完整显示。
  - 连 48 格都要不到：不用画面字幕，这局游戏用系统通知。
  - 内存整局保留。颜色转换在插件里做，游戏里只做合成（和 ps5-mvfg 自己菜单的合成是同一段代码）。

## 已知限制 / 还没在主机上验证的

- **普通内存方案还没在主机上跑过**。显存池方案在主机上崩过两次（见下），已放弃；现在字幕缓冲是游戏进程里的
  普通内存（`aligned_alloc`），插件用写控制块那套**已在主机上验证过**的调试接口写它。电脑上做了：用 v0.9 真实
  代码的端到端测试（96 格正常、48 格省内存模式字幕完整、画面只写进缓冲、控制块只写控制块、SDR/HDR 逐像素一致）、
  颜色转换和 ps5-mvfg 原函数逐位对比（1400 万个像素，0 差异）。编译器与官方 v0.9 同大版本（模块 clang 18，加载器
  clang/LLD 22）。没验证过的是：15 MB 这种规模的跨进程写（控制块只有 184 字节，机制相同但大得多）。
- **为什么改到普通内存**（崩溃过程）：字幕缓冲一开始是从插帧驱动的显存池/GPU 内存取的。插件跨进程写这块 GPU
  内存时，0.3.1（SDK 的 `kernel_proc_copyin`）在写第一张字幕时整机崩溃；0.3.2（改成查页表逐页写）不崩了但写第一张
  时线程卡死、心跳停、图层被隐藏。根因是跨进程写 GPU 映射内存本身不可靠——调试接口在它上面失效。0.3.3 改成普通
  内存后，插件只用写控制块那条验证过的路径，不再碰 GPU 内存。显存池那几版留在 `dist\mvfg-v09\previous-heap-version\`。
- **崩溃保护**：第一次写画面前在 `/data/gamesub/layer-guard.txt` 写一个带版本号的保护标记（落盘），正常运行 3 分钟
  或正常关闭后删掉。启动时若发现**同版本**标记，说明上次写画面时主机崩了，这次自动只用系统通知；发现旧版本的标记
  会自动删掉重试（所以换到 0.3.3 时，上次 0.3.2 留下的标记会被自动清掉，不用手动删）。写入耗时看日志
  `overlay … copied in … writes (… ms)`。
- 警情识别只用「警情包里的滤波模板合成的音频」测过：6 句里认出 3 句（短于 3 秒、空中单位/军方的句子没认出）。
  真实游戏声音和原始音频更接近，应该会更好，以实测为准。
- 系统通知会排队，两条之间至少隔 3 秒。
- 锁定后如果声音突然停了，引擎会再保持约 10 秒才判定丢失。

## 在电脑上检查

- `dist\gamesub-host.exe <目录>`：同一套引擎和主循环的电脑版，`gamesub.ini` 里写 `audio_source=replay` 和
  `replay_wav=<16 位 WAV>`，可以对录音跑一遍。设环境变量 `GAMESUB_FAKE_MVFG=gs`（或 `fm`）会模拟
  ps5-mvfg，`GAMESUB_PREVIEW_DIR=<目录>` 会把每张画面存成 PNG。
- `dist\hud-demo.exe <fonts> <输出目录>`：画面字幕样式演示（歌词滚动、路人、电台、警情），输出 PNG。
- `tests\mvfg_e2e.cpp`：插件 + 改版 ps5-mvfg（v0.9）+ VMA 的端到端测试（编译命令在文件开头；
  需要 PS5SX2 里 ps5-mvfg 编译用的 `vk_mem_alloc.h` 和 Vulkan 头文件）。
- `GAMESUB_FAKE_TILES=48`（和 `GAMESUB_FAKE_MVFG=gs` 一起）：模拟 ps5-mvfg 余量少只给 48 格，看省内存模式。
- `tests\display_format_eq.cpp`：插件的颜色转换和 ps5-mvfg 原函数逐位对比。
- `tests\police_wav.cpp` / `police_direct.cpp`：用警情包的模板合成测试音频、单独测警情匹配器。
- `tests\inflate_check.cpp/.py`：自带的 zlib 解压和 Python 结果逐包对比（PS5 上没有 zlib 库）。

## 构建

需要 `..\toolchain\ps5-payload-sdk`（v0.50）、`..\toolchain\llvm\bin`，电脑版另需 `..\toolchain\llvm-mingw`。

```
powershell -ExecutionPolicy Bypass -File build.ps1        # → dist\gamesub.elf
powershell -ExecutionPolicy Bypass -File build-host.ps1   # → dist\gamesub-host.exe, dist\hud-demo.exe
```

数据：
- `tools\make_subs.py`：subtitles.sqlite → subs.bin（电台/音乐/路人）。
- `tools\build_police_pack.py <GameSub 目录> <输出目录>`：从 GameSub 2.2.x 完整资源包里的警情数据生成
  `packs/police`（需要 numpy、numba、zstandard）。
- `tools\subset_fonts.py <字体> <输出> <packs>`：按字幕用到的字裁剪字体（需要 fonttools）。

## 代码结构

| 目录 | 内容 |
|---|---|
| `src/engine/` | 识别引擎（音频指纹、匹配、警情、对话跟踪）；PS5 与 PC 共用 |
| `src/hud/` | 电视叠加层：字体渲染、字幕/歌词/警情排版、与 ps5-mvfg 的图片桥接（协议 v4 逐格增量传输） |
| `src/ps5/` | PS5 payload：avcap2 音频、主循环、覆盖层运行器、跨进程写游戏内存（走内核 DMAP） |
| `src/host/` | PC 回放/预览外壳（`gamesub-host.exe`、`hud-demo.exe`），用同一套引擎离线调试 |
| `src/common/` | 配置、日志、通用工具 |
| `probe/` | 首个上机用的 avcap2 音频探针 |
| `tests/` | PC 端 e2e（`mvfg_e2e` 等，像素级校验叠加层） |
| `tools/` | 数据与字体构建脚本（见上一节） |
| `third_party/` | sqlite、stb_truetype（随仓库，便于一键编译） |

构建工具链（ps5-payload-sdk + LLVM、llvm-mingw）不在仓库里，路径见 `build.ps1` 顶部（默认 `..\toolchain`）。
原始字体不入库，请放到 `assets/fonts/`（思源黑体、Roboto Condensed，OFL，可从官方下载；许可文本已随仓库）。
配套的 **ps5-mvfg v0.9 改版**（`gamesub-v0.9` 分支，TV 叠加层）是另一个独立仓库。

## 许可与来源

GPL-3.0-or-later。识别引擎来自 gtavi-radio-zh-android（Veyra-LocalizationPlus GameSub 的移植）；字幕样式照
Veyra-LocalizationPlus；字体为思源黑体与 Roboto Condensed（SIL OFL，许可文件在 fonts 文件夹）；
stb_truetype（公有领域/MIT）；Avcap2 音频读取与 creds/notify 来自 HearBridge-PS5 / SoundBridge-PS5（见 `probe\NOTICE`）。
