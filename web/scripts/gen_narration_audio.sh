#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause
# Generate offline Chinese narration MP3 files (cue_01.mp3 .. cue_07.mp3)
# from web/public/audio/narration.json. Prefers edge-tts when installed;
# falls back cleanly to 100% offline espeak-ng + ffmpeg.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
AUDIO_DIR="${SCRIPT_DIR}/../public/audio"
MANIFEST="${AUDIO_DIR}/narration.json"

if [ ! -f "${MANIFEST}" ]; then
  echo "ERROR: missing ${MANIFEST}" >&2
  exit 1
fi

python3 - "${MANIFEST}" "${AUDIO_DIR}" <<'PY'
import json, os, shutil, subprocess, sys, tempfile

manifest_path, audio_dir = sys.argv[1], sys.argv[2]
with open(manifest_path, "r", encoding="utf-8") as f:
    data = json.load(f)

has_edge = shutil.which("edge-tts") is not None
has_espeak = shutil.which("espeak-ng") is not None
has_ffmpeg = shutil.which("ffmpeg") is not None

if not has_edge and not (has_espeak and has_ffmpeg):
    print("ERROR: need either `edge-tts` or (`espeak-ng` + `ffmpeg`)", file=sys.stderr)
    sys.exit(1)

for cue in data["cues"]:
    out_mp3 = os.path.join(audio_dir, cue["audioFile"])
    text = cue["subtitle"]
    print(f"[audio] generating {cue['audioFile']} ({cue['title']})...")
    if has_edge:
        subprocess.run(
            ["edge-tts", "--voice", "zh-CN-YunxiNeural", "--text", text, "--write-media", out_mp3],
            check=True,
        )
    else:
        with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tmp:
            wav_path = tmp.name
        try:
            subprocess.run(["espeak-ng", "-v", "cmn", "-s", "165", "-w", wav_path, text], check=True)
            subprocess.run(
                ["ffmpeg", "-y", "-loglevel", "error", "-i", wav_path, "-b:a", "48k", out_mp3],
                check=True,
            )
        finally:
            if os.path.exists(wav_path):
                os.remove(wav_path)

print("[audio] done.")
PY
