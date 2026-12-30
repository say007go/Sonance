<p align="center">
  <img src="assets/icon-256.png" width="96" height="96" alt="Sonance Icon" />
</p>

<h1 align="center">Sonance（声映）</h1>

<p align="center">
  轻量、原生、纯离线的 Windows 11 语音内录与实时转写工具<br/>
  纯 C++17 + Direct2D / DirectWrite 原生绘制 · 绿色便携免安装 · 全程零联网运行
</p>

<p align="center">
  <a href="https://github.com/say007go/Sonance">GitHub 仓库</a> ·
  <a href="#功能特性">功能特性</a> ·
  <a href="#快速使用">快速使用</a> ·
  <a href="#模型说明">模型说明</a> ·
  <a href="#从源码构建">从源码构建</a>
</p>

---

## 功能特性

- **实时内录与流式转写**
  - 基于 Windows 原生 WASAPI 采集系统正在播放的声音（网课、会议、直播、视频），约 0.5 秒低延迟实时出字。
  - 上方原生编辑区实时呈现已定稿与当前重解码正文（随时可翻看、选中、复制），底部独立实时条显示最新尾字，不闪屏、不打断选区。
  - 支持录制中 **暂停 / 继续**，暂停期间自动冻结时间轴，续录无缝衔接同一份文稿与录音。
- **全上下文高精度精修 + 声纹说话人区分**
  - 停录后自动对完整录音执行 `tinyasr` 全上下文 `beam=4` 二遍精修与自动分段（支持随时点击「跳过」保留实时稿）。
  - 支持可选侧载 **声纹识别模型**（如 `3D-Speaker CAM++`），停录或离线导入后自动聚类标注 `[说话人 1]`、`[说话人 2]`……，适合多人会议与访谈纪要。
- **三选一音源与工程级稳健采集**
  - 支持 **仅系统声 / 系统 + 麦 / 仅麦克风** 三种模式；系统内录保持数字原声，麦克风轨内置高通滤波、自适应降噪与自动增益（界面一键开关）。
  - 监听系统默认音频设备热切换（录制中插拔耳机/切扬声器自动重连不断录）；采用 `QueryPerformanceCounter` 高精度单调时钟补零静音帧，长时间静音后时间轴依然精准。
- **离线音视频文件直转**
  - 点击「导入音频」或直接将 `.wav` / `.mp3` / `.m4a` / `.flac` / `.wma` / `.mp4` 拖入窗口，调用系统原生 Media Foundation 解码并后台离线转写，支持进度显示与中途取消。
- **Windows 11 Fluent 视觉与极简便携**
  - 遵循 Windows 11 浅色 / 深色 / 跟随系统主题与 Per-Monitor DPI V2 缩放，标题栏与主界面色彩统一无割裂；滚动条自动适配深色主题并按需显隐。
  - 主程序 `Sonance.exe` 约 **2.1 MB**，零外部运行库依赖；模型全部放在同目录 `models\` 侧载管理（拖入窗口即可自动导入），录音自动写入，点击保存可配对保存 `.md` 与 `.wav`，导入音视频仅保存 `.md`。

---

## 快速使用

**文稿保存**　录制中和暂停时，可用“存快照”把屏幕上的文字另存为独立 Markdown 文件，重复操作会自动编号。快照可能含暂未定稿的内容，不会清除草稿或更改正式保存路径。准备、导入、精修期间不能保存正式稿。停录后请等待精修完成或选择跳过，再点击“保存 .md”。跳过时若后台积压较多，实时稿可能不完整，可重新导入录音。

**实时识别异常**　状态栏会区分积压恢复和识别停止。实时识别停止时，如录音仍在写入，请保留 WAV 并等待停录精修；设备断开、磁盘写入失败请另行检查提示。

**模型管理**　拖入模型会在后台试加载，通过后才替换原文件。首次配置可同时拖入语音模型和 VAD。存在多个声纹模型时，点击设置中的声纹模型名称可依次切换并记住选择。

关闭录音窗口前可选择精修保存、停止并确认实时稿或维持录制。准备录音时可取消，设备准备超时（15 秒）后取消并隔离迟到的设备响应，模型调用需等当前步骤返回。识别严重积压时将跳过积压段恢复实时出字，缺口由停录精修补回。导入期间原稿保持只读，成功后切换文稿。

程序在同目录的 sonance.recovery 中记录草稿或录音所在的文件夹路径。跨目录恢复需要原目录仍可访问。分卷录音请保留首个 WAV、后续分卷及 .sonance.parts 清单，重新导入首卷可连续转写。

录音时每约 5 秒更新 WAV 长度，未保存的文稿每约 15 秒在当前任务目录生成本地草稿。启动时会在后台检查本机固定磁盘上的当前及历史保存目录。网络或移动磁盘请在接通后、开始任务前，在设置中选定对应保存目录，再点击“检查恢复文件”。主动放弃文稿会移除对应草稿。录音文件仍然保留。导入同名文件后首次保存会自动编号，再次保存同一篇文稿会更新原文件。

1. 前往 [Releases](https://github.com/say007go/Sonance/releases) 下载包含预置中文模型的便携压缩包并解压到任意可写目录（或直接运行含 `models\` 的文件夹）。
2. 双击 `Sonance.exe` 启动，选择音源与语言，点击 **开始录制** 或按全局快捷键 **`Ctrl+Alt+R`**（可在设置中修改）。
3. 录制中可随时点击 **暂停 / 继续**；点击 **停止** 后自动执行全上下文精修与自动分段，完成后点击 **保存 .md**（默认保存至 `recordings\`）。
4. 如需转写已有录音或视频，直接将文件拖入窗口，或点击左下角 **导入音频**。

> **Windows SmartScreen 提示**：本软件为无商业签名的开源程序，首次运行若弹出「Windows 已保护你的电脑」，点击 **「更多信息」→「仍要运行」** 即可。

---

录制和导入期间正文只读，可选中复制。向上翻阅后，点击实时栏的“到底”可恢复跟随。转写结束后可编辑。设置面板内容较多时用滚轮滚动。每次拖入多个音视频只处理第一个。运行库需手动放置，不能直接拖入。

声纹分析会再次顺序读取音频，分析结束前请勿移动源文件。短促发言可能不标注，建议核对重要会议的人名。录音采用标准 WAV，每约 2 GB 自动分卷（.part2.wav 等），正常停录会连续读取各分卷生成一份文稿。

启用声纹后，点击底部说话人数和覆盖率可查看片段统计。时长覆盖率只计算实际读取并标注的片段时长，短片段仍计入总时长。有效片段标注率排除因过短跳过的片段。两项指标都不代表身份识别准确率。音频中的短促应答、噪声及多人重叠可能影响结果。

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
3. 打包不含个人配置与本地录音的干净便携发布包至 `release/Sonance-<版本号>-win-x64.zip`。

---

## 开源许可与致谢

- 本项目采用 [MIT License](LICENSE) 开源。
- 内置界面矢量图标：[Microsoft Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons)（MIT License）
- 语音识别引擎与模型：[dkaraush/tinyasr](https://github.com/dkaraush/tinyasr)（Apache License 2.0）
- 语音活动检测：[Silero VAD](https://github.com/snakers4/silero-vad)（MIT License）
- 可选声纹识别模型：[3D-Speaker CAM++](https://github.com/modelscope/3D-Speaker) / [k2-fsa/sherpa-onnx](https://github.com/k2-fsa/sherpa-onnx)（Apache License 2.0）

---

## 开发者信息

- **开发者**：圣婴
- **微信**：`say007go`
- **项目地址**：https://github.com/say007go/Sonance

### 回归与重复打包

版本以 build.ps1 的 Version 参数为准。重复打包自动创建 -r1、-r2 等新文件，不覆盖旧包。发布时逐项检查压缩包内容，并输出同名 .sha256 校验文件。运行 pwsh -File ./build.ps1 -Regression 可在外部 BuildRoot 创建隔离回归目录。需自行提供该目录的 dialog_2spk.wav（16 kHz、单声道、16 位 PCM、标准 44 字节头，约 27.5 秒，0–9 秒 A、9–20 秒 B、20 秒起 A 的中文对话）。样本、生成的长音频、转写和截图均留在本机测试目录，正式包不包含这些文件。

可选的 -DeviceCheck 会在回归时使用本机默认播放设备短暂测试 WASAPI 六轮启停和暂停，记录采样率与帧数，不保存设备音频，不启用麦克风。常规 -Regression 不打开音频设备。
