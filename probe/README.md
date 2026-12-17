# GameSub 音频探测 ELF

这次测试要回答两个问题：

1. **在你的 PS5（11.60）上，一个普通 payload 能不能拿到游戏的声音？**
2. **玩 GTA6（开着 ps5-mvfg）时，主机还剩多少 CPU 和内存？** 这决定了正式版识别引擎可以用多少资源。

声音来自系统的远程游玩混音（`libSceAvcap2`），**不碰 GTA6 进程**，和 HearBridge、
SoundBridge、BlueBird 用的是同一套方法。读够 20 秒后把结果写进 `/data/gamesub/probe/`，
并弹系统通知告诉你成没成功。

## 使用

1. 启动 GTA6，进入游戏世界，最好站在路人多的地方或开着车载电台，**保证一直有声音**。
   ps5-mvfg 照常开着：要测的就是你平时玩的状态。
2. 关掉 HearBridge、SoundBridge、BlueBird 这类也在读远程游玩音频的 payload（如果你装了）。
3. 把 `dist/gamesub-audio-probe.elf` 发到 ELF loader（9021 端口），任选一种：
   - `powershell -ExecutionPolicy Bypass -File build.ps1 -Send <PS5的IP>`（编译 + 发送）
   - 或者用你平时发 payload 的工具发这个 .elf
4. 看到通知「GameSub 音频探测开始」后，继续正常玩约 25 秒，等第二条通知：
   - **成功**：显示秒数、格式、声道、音量、系统 CPU 占用（每个核）、本程序的 CPU 和内存。
   - **能打开，但全是静音**：请确认游戏在出声后再试一次。
   - **失败**：显示卡在哪一步和返回码。

想录得更长（比如两分钟的路人对话，后面拿来在电脑上测识别），在 PS5 上建一个
`/data/gamesub/probe_seconds.txt`，里面写秒数（5–600）。

## 把结果发给我

用 FTP 取回 `/data/gamesub/probe/` 里的文件：

| 文件 | 内容 |
|---|---|
| `report.txt` | 结论、固件、能用的打开方式和读取设置、格式、声道、音量；CPU、内存、缓冲测试 |
| `probe.log` | 每一步的返回值，采集期间每秒一行资源占用 |
| `capture.wav` | 48 kHz 16 位立体声，电脑上能直接播放 |
| `capture.raw` | ReadAudio 返回的原始字节（只保留 60 秒以内的录音；更长的录音只留 WAV） |

把 `report.txt` 和 `probe.log` 贴给我就行；`capture.wav` 自己听一下是不是游戏声。

## 它测了哪些资源

| 项目 | 用途 |
|---|---|
| 系统每个核的 CPU 占用（每秒一次，以及整段平均） | 游戏运行时还剩多少 CPU，正式版识别线程放在哪个核、开几个线程 |
| 本程序每个阶段的 CPU 时间、每秒 ReadAudio 调用次数、每次调用的耗时 | 读音频本身的开销 |
| 本程序运行在哪个核、允许运行在哪些核 | 是否和游戏抢同一个核 |
| 本程序的峰值内存、还能申请的 flexible 内存、系统空闲内存 | 识别索引约 180 MB（电台 43 + 音乐 62 + 路人 78 MB），要确认放得下，再决定一次性映射还是按需读取 |
| 缓冲测试：故意停 50 / 100 / 200 / 400 / 800 ms 不读，看系统替我们存了多少音频 | 如果系统能存几百毫秒，正式版每秒只需醒来几次，不用每 10 ms 查一次 |

系统 CPU 有两种测法，哪种在 11.60 上能用就用哪种：
- `kern.cp_times`：FreeBSD 自带的每核计时；
- 每个核空闲线程（SceIdleCpuN）的运行时间：PrefBar / ps5-mvfg 性能浮窗用的就是这种。

这些额外的系统函数都在运行时查找，不写进导入表；某个函数在 11.60 上不存在时，报告里显示
`n/a`，不会影响 payload 加载。

## 探测程序自己的开销

它和 GTA6、ps5-mvfg 同时运行，所以写得尽量轻：

- **线程**：只有一个，运行约 25 秒后退出，不常驻。
- **内存**：缓冲区一共约 100 KB（空闲线程法另外需要 120 KB）。
- **读音频**：
  - 系统每 21.3 ms 产出一块（1024 帧）。
  - 读到数据就接着读，直到读空。
  - 读空后睡 10 ms。HearBridge/SoundBridge 只睡 1 ms，每秒要发约 1000 次 IPC 调用；这里约 100 次。
- **写文件**：按 64 KB 一批写入，每秒约 6 次，不再每读一块写一次。
- **资源采样**：每秒一次。采样本身的开销单独统计，计算本程序的 CPU 占用时会扣除。
- **游戏结束后的分析和转 WAV**：每处理约 1.4 秒音频就让出一次 CPU；判断格式只看前约 2 秒。

## 它具体做了什么

1. 加载 `libSceIpmi.sprx`、`libSceAvcap2.sprx`，解析 7 个 `sceAvcap2*` 函数。
2. `sceAvcap2Initialize` → `sceAvcap2OpenAudio`（参数块 0x38 字节，source = 2 即远程游玩混音）→
   `sceAvcap2Start`。依次尝试三种进程身份：自身、Avcap2、ShellCore（与 HearBridge 相同）。
3. 依次尝试读取设置：缓冲 0x2000 / 0x4000 / 0x1000，flag 1 / 0。13.60 上只有 0x2000 可用；
   11.60 未知，所以都试一遍，记录哪种能用。
4. 连续读取 N 秒，原样落盘；同时每秒记录一次资源占用。
5. 缓冲测试（约 2 秒，这段音频不保存），然后 Stop / Close / Terminate。
6. 离线判断格式（float32 / int16），按字节率推算声道数，统计每秒音量，转成 WAV。

## 构建

Windows（本目录的 `build.ps1`）：需要 `..\..\toolchain\ps5-payload-sdk`（v0.50）和
`..\..\toolchain\llvm\bin`（LLVM 19 的 clang、ld.lld、llvm-readelf）。

Linux / WSL：`export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk && make`。

构建会检查 ELF 的导入表：只允许 HearBridge 1.0.2 用过、已知在 10.20 及以上固件能加载的
符号。导入表里只要多一个固件上不存在的符号，payload 就会在 `main()` 之前悄悄退出。

许可：GPL-3.0-or-later，来源见 `NOTICE`。
