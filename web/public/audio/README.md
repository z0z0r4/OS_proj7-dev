# 离线中文语音讲解资产目录

本目录存放 7 段离线中文讲解音频（`cue_01.mp3` .. `cue_07.mp3`）与字幕时间轴配置 [`narration.json`](narration.json)。

- **零报错自动降级**：若本地未放置 `.mp3` 文件或界面开启静音，控制台通过 `/api/narration` 探测文件状态并自动以纯字幕节奏模式配合事件屏障同步运行，不会产生 404 报错。
- **生成本地离线语音**：可运行 `bash web/scripts/gen_narration_audio.sh`（优先使用 `edge-tts`，无网络时自动回退至本地 `espeak-ng` + `ffmpeg`），或直接将人工录制的中文讲解覆盖为 `cue_01.mp3` .. `cue_07.mp3` 即可即时生效。
