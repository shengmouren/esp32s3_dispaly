"""Convert one video for the ESP32-S3 library using FFmpeg on the computer."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def convert(source, directory, ffmpeg, silent):
    if not source.is_file():
        raise ValueError(f"找不到输入视频：{source}")
    directory.mkdir(parents=True, exist_ok=True)
    picture = directory / (source.stem + ".mjp")
    audio = picture.with_suffix(".pcm")
    if picture.exists() or audio.exists():
        raise ValueError("目标目录已有同名视频或音轨，请换一个文件名。")

    # Fit the display using the source display aspect ratio, then rotate into panel coordinates.
    vf = ("fps=25:start_time=0,"
          "scale=w='max(2,trunc(min(480,320*dar)/2)*2)':h='max(2,trunc(min(320,480/dar)/2)*2)',"
          "setsar=1,pad=480:320:(ow-iw)/2:(oh-ih)/2,transpose=cclock")
    common = [ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-i", str(source)]
    with tempfile.TemporaryDirectory(prefix=".video-", dir=directory) as tmp:
        frames = Path(tmp) / "picture.mjp"
        sound = Path(tmp) / "sound.pcm"
        subprocess.run(common + ["-map", "0:v:0", "-an", "-vf", vf, "-c:v", "mjpeg",
                                 "-pix_fmt", "yuvj420p", "-q:v", "6", "-f", "mjpeg", str(frames)], check=True)
        if not frames.stat().st_size:
            raise ValueError("视频没有可转换的画面。")
        outputs = []
        if not silent:
            result = subprocess.run(common + ["-map", "0:a:0", "-vn", "-af", "aresample=16000:async=1:first_pts=0",
                                              "-ac", "1", "-ar", "16000", "-c:a", "pcm_s16le", "-f", "s16le",
                                              str(sound)], stderr=subprocess.PIPE)
            if result.returncode == 0 and sound.stat().st_size:
                outputs.append((sound, audio))
            elif result.returncode and b"matches no streams" not in result.stderr:
                raise ValueError(result.stderr.decode(errors="replace").strip())
        outputs.append((frames, picture))
        created = []
        try:
            for stage, dest in outputs:
                with dest.open("xb"):
                    created.append(dest)
                os.replace(stage, dest)
        except OSError:
            for dest in created:
                dest.unlink(missing_ok=True)
            raise
    return created


def convert_mp4(source, directory, ffmpeg, silent):
    if not source.is_file():
        raise ValueError(f"找不到输入视频：{source}")
    directory.mkdir(parents=True, exist_ok=True)
    dest = directory / (source.stem + ".mp4")
    if dest.exists():
        raise ValueError("目标目录已有同名 MP4，请另选目录。")
    with tempfile.TemporaryDirectory(prefix=".video-", dir=directory) as tmp:
        stage = Path(tmp) / "clip.mp4"
        filters = ("fps=16,scale=w='max(2,trunc(min(256,144*dar)/2)*2)':"
                   "h='max(2,trunc(min(144,256/dar)/2)*2)',setsar=1")
        cmd = [ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "error", "-i", str(source),
               "-map", "0:v:0", "-vf", filters, "-c:v", "libx264", "-profile:v", "baseline",
               "-preset", "ultrafast", "-tune", "fastdecode", "-pix_fmt", "yuv420p",
               "-level:v", "2.0", "-g", "16", "-bf", "0", "-crf", "25", "-maxrate", "450k", "-bufsize", "900k"]
        cmd += ["-an"] if silent else ["-map", "0:a:0?", "-c:a", "aac", "-ac", "1", "-ar", "16000", "-b:a", "48k"]
        subprocess.run(cmd + ["-movflags", "+faststart", str(stage)], check=True)
        with dest.open("xb"):
            pass
        try:
            os.replace(stage, dest)
        except OSError:
            dest.unlink(missing_ok=True)
            raise
    return [dest]


def main():
    parser = argparse.ArgumentParser(description="转换为板上可播放的 MJPEG 或带内嵌音轨的 MP4。")
    parser.add_argument("source", type=Path, help="原始视频，例如 MP4")
    parser.add_argument("directory", type=Path, help="输出目录，例如 TF 卡的 video 文件夹")
    parser.add_argument("--ffmpeg", default="ffmpeg", help="ffmpeg 可执行文件路径")
    parser.add_argument("--silent", action="store_true", help="仅转换画面")
    parser.add_argument("--mp4", action="store_true", help="输出一个带内嵌音轨的 H.264 Baseline MP4")
    args = parser.parse_args()
    try:
        for dest in (convert_mp4 if args.mp4 else convert)(args.source, args.directory, args.ffmpeg, args.silent):
            print(dest)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"转换失败：{exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
