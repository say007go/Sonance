<p align="center">
  <img src="assets/icon-256.png" width="96" height="96" alt="Sonance Icon" />
</p>

<h1 align="center">Sonance（声映）</h1>

<p align="center">
  基于开源引擎 <a href="https://github.com/dkaraush/tinyasr"><strong>tinyasr</strong></a> 构建的轻量、原生、纯离线 Windows 11 语音内录与实时转写工具<br/>
  纯 C++17 + Direct2D / DirectWrite 原生绘制 · 绿色便携免安装 · 全程零联网运行
</p>

<p align="center">
  <a href="https://github.com/say007go/Sonance">GitHub 仓库</a> ·
  <a href="#关于-tinyasr-引擎优势与不足">关于 tinyasr</a> ·
  <a href="#功能特性">功能特性</a> ·
  <a href="#快速使用">快速使用</a> ·
  <a href="#模型说明">模型说明</a> ·
  <a href="#从源码构建">从源码构建</a>
</p>

---

## 关于 tinyasr 引擎：优势与不足

**Sonance（声映）** 是基于开源端侧语音识别引擎 **[dkaraush/tinyasr](https://github.com/dkaraush/tinyasr)**（Apache License 2.0）打造的 Windows 11 桌面客户端。项目将 `tinyasr` 的 Rust/C API 静态链接进原生 C++17 程序中，配合 Windows WASAPI 内录、Media Foundation 离线解码与可选的声纹模型，实现开箱即用的离线转写体验。

选择 `tinyasr` 是一次在**体积、速度、隐私与通用识别上限**之间的明确取舍，以下客观说明其优势与不足，帮助你判断它是否适合你的场景：

### 优势
- **极致轻量，无需显卡**：中文 INT4 量化 Zipformer 模型（`zh.tzf`）仅约 **47 MB**，主程序 `Sonance.exe` 仅约 **2.1 MB**；不依赖 GPU、Python 或 CUDA 环境，普通轻薄本纯 CPU 解压即用。
- **低延迟流式出字 + 低内存长音频精修**：录制时约 **0.5 秒** 实时上屏；停录与离线导入采用有界滑窗全上下文 `beam=4` 二遍精修，即使处理数小时长录音，内存占用依然极低。
- **自带标点分段与多语种扩展**：搭配 `tinypar.tpar` 可在本地自动完成长文本分段，并支持按需侧载 75+ 语种模型。
- **100% 本地离线**：音频与转写文本全程不离开本机，适合会议、内训、访谈等对数据隐私敏感的场景。

### 不足与适用边界
- **特殊词语与专有名词识别率有限**：受限于 47 MB 端侧 INT4 小模型的参数规模与语言先验，对于**冷门词、人名、企业/产品名、行业专业术语以及高频中英混杂缩写**，识别准确率弱于云端大模型或数百 MB～数 GB 的本地大模型（如 Whisper-large、Paraformer、SenseVoice 等），容易出现同音误写。
- **单语种识别**：每次会话聚焦于选定的单一语种，不支持在同一段发言中自动无感切换多语种。
- **复杂声学环境敏感**：在明显背景噪音、远场混响、多人同时重叠说话或较重方言/口音下，识别准确度会有所下降。

> **适用建议**：非常适合日常网课、会议纪要、视频/直播速记、访谈初稿等看重**隐私、便携、零配置、低占用**的场景；用于正式发布或对专有名词准确度要求极高的文稿时，建议在转写完成后结合录音快速校对。

---

## 功能特性

- **实时内录与流式转写**
  - 基于 Windows 原生 WASAPI 采集系统正在播放的声音（网课、会议、直播、视频），约 0.5 秒低延迟实时出字。
  - 上方原生编辑区实时呈现已定稿与当前重解码正文（随时可翻看、选中、复制），底部独立实时条显示最新尾字，不闪屏、不打断选区。
  - 支持录制中 **暂停 / 继续**，暂停期间自动冻结时间轴，续录无缝衔接同一份文稿与录音。
- **全上下文高精度精修 + 声纹说话人区分**
  - 停录后自动对完整录音执行 `tinyasr` 全上下文 `beam=4` 二遍精修与自动分段（支持随时点击「跳过」保留实时稿）。
  - 支持可选侧载 **声纹识别模型**（如 `3D-Speaker CAM++`），停录或离线导入后自动聚类标注 `[说话人 1]`、`[说话人 2]`……，并支持段内说话人切换探测，适合多人会议与访谈纪要。
- **三选一音源与工程级稳健采集**
  - 支持 **仅系统声 / 系统 + 麦 / 仅麦克风** 三种模式；系统内录保持数字原声，麦克风轨内置高通滤波、自适应降噪与自动增益（界面一键开关）。
  - 监听系统默认音频设备热切换（录制中插拔耳机/切扬声器自动重连不断录）；采用 `QueryPerformanceCounter` 高精度单调时钟补零静音帧并排除系统休眠时长，长时间录制时间轴依然精准。
- **离线音视频文件直转**
  - 点击「导入音频」或直接将 `.wav` / `.mp3` / `.m4a` / `.flac` / `.wma` / `.mp4` 拖入窗口，调用系统原生 Media Foundation 解码并后台离线转写，支持进度显示与中途取消。
- **Windows 11 Fluent 视觉与极简便携**
  - 遵循 Windows 11 浅色 / 深色 / 跟随系统主题与 Per-Monitor DPI V2 缩放，标题栏与主界面色彩统一无割裂；滚动条自动适配深色主题并按需显隐。
  - 零外部运行库依赖；模型全部放在同目录 `models\` 侧载管理（拖入窗口后台试加载后自动导入），录音自动写入，正式保存配对生成 `.md` 与 `.wav`，导入音视频仅保存 `.md`。

---

## 快速使用

1. 前往 [Releases](https://github.com/say007go/Sonance/releases) 下载包含预置中文模型的便携压缩包，解压到任意可写目录（或直接运行含 `models\` 的文件夹）。
2. 双击 `Sonance.exe` 启动，选择音源与语言，点击 **开始录制** 或按全局快捷键 **`Ctrl+Alt+R`**（可在设置中修改）。
3. 录制中可随时点击 **暂停 / 继续** 或 **存快照**；点击 **停止** 后自动执行全上下文精修与自动分段，完成后点击 **保存 .md**（默认保存至 `recordings\`）。
4. 如需转写已有录音或视频，直接将文件拖入窗口，或点击左下角 **导入音频**。

> **Windows SmartScreen 提示**：本软件为无商业签名的开源程序，首次运行若弹出「Windows 已保护你的电脑」，点击 **「更多信息」→「仍要运行」** 即可。

### 使用细节与保护机制

- **文稿保存与快照**：录制中和暂停时，可用「存快照」把屏幕文字另存为独立 Markdown 文件（自动编号），快照可能含暂未定稿内容，不会清除草稿或更改正式保存路径。准备、导入、精修期间不能保存正式稿，请等精修完成或点击「跳过」后再点击「保存 .md」。导入同名文件首次保存自动编号，再次保存同一篇文稿会更新原文件。
- **阅读与编辑**：录制和导入期间正文只读但可选中复制；向上翻阅后，点击实时栏「到底」恢复自动跟随；转写结束后可直接编辑。设置面板内容较多时可用滚轮滚动。每次拖入多个音视频仅处理第一个。
- **实时异常与准备取消**：准备录音时可随时取消，设备准备超时（15 秒）后自动取消并隔离迟到的设备响应。状态栏会区分「积压恢复」与「实时识别停止」：积压时将跳过积压段恢复实时出字，缺口由停录精修补回；若实时识别停止但录音仍在写入，请保留 WAV 并等待停录精修；若遇设备断开或磁盘写入失败，请按提示检查。关闭录音窗口前可选择精修保存、停止并确认实时稿或维持录制。
- **自动草稿、分卷与中断恢复**：录音时每约 5 秒更新 WAV 长度，未保存文稿每约 15 秒生成本地草稿；录音采用标准 WAV，每约 2 GB 自动分卷（`.part2.wav` 等）并生成 `.sonance.parts` 清单，保留首卷、后续分卷与清单后重新导入首卷即可连续转写。同目录 `sonance.recovery` 记录历史保存目录，启动时后台自动检查本机固定磁盘；网络或移动磁盘请在接通后、开始任务前，于设置中选定保存目录并点击「检查恢复文件」。主动放弃文稿会移除对应草稿，录音文件始终保留。
- **声纹分析说明**：声纹分析会再次顺序读取音频，结束前请勿移动源文件。启用声纹后，点击底部说话人数和覆盖率可查看详细统计：时长覆盖率计算实际读取并标注的时长占比（短片段计入总时长），有效片段标注率排除因过短跳过的片段，两项指标均不代表身份识别准确率。短促应答、噪声及多人重叠可能影响结果，重要会议建议核对人名。
- **模型管理**：拖入模型会在后台试加载，通过后才替换原文件；首次配置可同时拖入 `.tzf` 和 `silero_vad.onnx`；运行库（`onnxruntime.dll`）需手动放置，不支持拖入。存在多个声纹模型时，在设置中点击声纹模型名称即可循环切换并记住选择。

---

## 模型说明

所有模型均存放在 `Sonance.exe` 同目录的 `models\` 文件夹中，软件本体全程不联网：

| 分类 | 文件 | 用途 | 必需 |
| --- | --- | --- | --- |
| **语音识别模型** | `zh.tzf`（或其他语种 `.tzf`） | INT4 量化 Zipformer 语音识别（支持 75+ 语种） | 是 |
| **语音识别模型** | `silero_vad.onnx` | 语音活动检测（过滤静音与背景噪音） | 是 |
| **语音识别模型** | `tinypar.tpar` | 长文本自动分段 | 推荐 |
| **声纹识别模型** | `3dspeaker_campplus_zh.onnx` + `onnxruntime.dll` | 多人会议/访谈自动区分说话人（按需动态加载） | 可选 |

- 更多语言模型可从 [HuggingFace · TelegramMessenger/TinyASR](https://huggingface.co/TelegramMessenger/TinyASR/tree/main/models) 下载 `.gz` 解压后直接拖入 Sonance 窗口。
- 声纹模型可从 [sherpa-onnx speaker-recognition-models](https://github.com/k2-fsa/sherpa-onnx/releases/tag/speaker-recongition-models) 获取，并搭配官方 Windows x64 `onnxruntime.dll` 一并放入 `models\`，随后在设置页勾选启用即可。

---

## 从源码构建

环境要求：Windows 10/11、PowerShell 7、[LLVM-MinGW (UCRT x86_64)](https://github.com/mstorsjo/llvm-mingw)、便携 Rust（`x86_64-pc-windows-gnullvm` 目标，用于静态编译 `tinyasr` C API）。

```powershell
pwsh -File ./build.ps1 -Test -Smoke -Package
```

构建脚本会自动完成：
1. 编译 Win32 资源与 C++17 静态可执行程序 `Sonance.exe`。
2. 执行内置回归自测（`--test`）与主窗口烟测（`--smoke`）。
3. 打包不含个人配置与本地录音的干净便携发布包至 `release/Sonance-<版本号>-win-x64.zip`，逐项核验压缩包内容并输出同名 `.sha256` 校验文件。

### 回归与重复打包

版本以 `build.ps1` 的 `Version` 参数为准，重复打包会自动创建 `-r1`、`-r2` 等新文件，不覆盖旧包。运行 `pwsh -File ./build.ps1 -Regression` 可在外部 `BuildRoot` 创建隔离回归目录（需自行提供 `dialog_2spk.wav`：16 kHz、单声道、16 位 PCM、标准 44 字节头，约 27.5 秒，0–9 秒 A、9–20 秒 B、20 秒起 A 的中文对话）。样本、生成的长音频、转写和截图均留在本机测试目录，正式包不包含这些文件。

可选的 `-DeviceCheck` 会在回归时使用本机默认播放设备短暂测试 WASAPI 六轮启停和暂停，记录采样率与帧数，不保存设备音频，不启用麦克风。常规 `-Regression` 不打开音频设备。

---

## 开源许可与致谢

- 本项目采用 [MIT License](LICENSE) 开源。
- 核心语音识别引擎与模型：[dkaraush/tinyasr](https://github.com/dkaraush/tinyasr)（Apache License 2.0）
- 语音活动检测：[Silero VAD](https://github.com/snakers4/silero-vad)（MIT License）
- 可选声纹识别模型：[3D-Speaker CAM++](https://github.com/modelscope/3D-Speaker) / [k2-fsa/sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx)（Apache License 2.0）
- 内置界面矢量图标：[Microsoft Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons)（MIT License）

---

## 开发者信息

- **开发者**：圣婴
- **微信**：`say007go`
- **项目地址**：https://github.com/say007go/Sonance
