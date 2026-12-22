#!/usr/bin/env python3
"""写录像状态文件，由 record_app_control.sh 调用。

录像过程中 record_app 每秒写一次状态文件。这个脚本只在它没有运行时写：
  starting  启动录像之前，换掉上一次录像的内容
  finish    录像程序退出之后，检查 MP4 并写入结果，同时在 MP4 旁边生成同名的 .json 说明文件
  refresh   查询状态时，更新磁盘和摄像头状态；上一次录像没来得及写结果（例如断电）时补写
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

BUSY_STATES = {"starting", "running", "stopping"}
OUTPUT_LINE = "run_record_app_live_mux: output_mp4="

# 从状态文件抄到说明文件中的内容
SIDECAR_KEYS = (
    "record_profile", "video_width", "video_height", "video_fps", "preview_width", "preview_height", "preview_fps",
    "audio_enabled", "audio_status", "container", "capture_started_at", "recording_elapsed_ms", "startup_latency_ms",
    "actual_capture_width", "actual_capture_height", "actual_capture_fps", "actual_pixfmt", "fps_mismatch_warning",
    "encoder_input_frames", "encoder_output_frames", "encoder_callback_max_ms", "encoder_callback_over_20ms_count",
    "encoder_callback_over_100ms_count", "encoder_callback_over_500ms_count", "writer_write_max_ms",
    "writer_write_over_100ms_count",
)


def load(path):
    """读不出来时当作没有状态：不能因为文件损坏就停不了录像。"""
    try:
        with open(path, encoding="utf-8") as file:
            status = json.load(file)
        return status if isinstance(status, dict) else {}
    except (OSError, ValueError):
        return {}


def write_json(path, data):
    """先写临时文件再改名，读取方不会看到写了一半的内容。"""
    folder = os.path.dirname(os.path.abspath(path))
    os.makedirs(folder, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=".status.", suffix=".tmp", dir=folder)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as file:
            json.dump(data, file, ensure_ascii=False, indent=2)
            file.write("\n")
            file.flush()
            os.fsync(file.fileno())
        os.chmod(temporary, 0o644)
        os.replace(temporary, path)
    except BaseException:
        os.unlink(temporary)
        raise


def env_int(name):
    value = os.environ.get(name, "")
    return int(value) if value.isdigit() else 0


def update_device_info(status, status_path):
    folder = os.path.dirname(status.get("last_record_path") or "")
    if not os.path.isdir(folder):
        folder = os.path.dirname(os.path.abspath(status_path))
    status["disk_free_bytes"] = shutil.disk_usage(folder).free
    camera = os.environ.get("RECORD_APP_CAPTURE_DEVICE") or "/dev/video-camera0"
    status["camera_status"] = "ok" if os.path.exists(camera) else "unavailable"


def output_from_log(log_path):
    """录像文件的路径由运行脚本决定，它在删掉同名旧文件之后打印。没有这一行说明还没开始录。"""
    path = ""
    try:
        with open(log_path, encoding="utf-8", errors="replace") as file:
            for line in file:
                if line.startswith(OUTPUT_LINE):
                    path = line[len(OUTPUT_LINE):].rstrip("\n")
    except OSError:
        pass
    return path


def recorded_files(output):
    """这次录像的全部文件，按录制顺序排列：a.mp4 本身，或者分段 a_part000.mp4、a_part001.mp4……"""
    folder, name = os.path.split(output)
    pattern = re.compile(re.escape(os.path.splitext(name)[0]) + r"_part(\d{3,})\.mp4")
    parts = []
    if name and os.path.isdir(folder):
        parts = [(int(match.group(1)), match.group(0)) for match in map(pattern.fullmatch, os.listdir(folder)) if match]
    if parts:
        return [os.path.join(folder, part) for _, part in sorted(parts)]
    return [output] if os.path.isfile(output) else []


def probe(mp4):
    """用 ffprobe 读取视频信息。读不出视频说明文件不完整，返回 None。"""
    command = ["ffprobe", "-v", "error", "-select_streams", "v:0", "-of", "json", "-show_entries",
               "stream=codec_name,width,height,avg_frame_rate,bit_rate,duration,nb_frames", mp4]
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=10, check=False)
        stream = json.loads(result.stdout)["streams"][0]
    except (OSError, subprocess.TimeoutExpired, ValueError, KeyError, IndexError):
        return None
    # ffprobe 把 bit_rate、nb_frames 这类整数写成字符串
    return {"output_" + key: int(value) if str(value).isdigit() else value for key, value in stream.items()}


def finish(status, log_path, result, exit_code):
    """根据录像文件和退出码得出结果，返回是否成功。"""
    output = output_from_log(log_path)
    files = recorded_files(output)
    size = sum(os.path.getsize(path) for path in files)
    # 前面的分段在切换时已经写完，中断只影响最后一段。从后往前找，最后一段刚开头就中断时用前一段的信息
    mp4, video = files[-1] if files else output, None
    for path in reversed(files):
        video = probe(path) if os.path.getsize(path) > 0 else None
        if video:
            mp4 = path
            break
    captured = bool(status.get("capture_started_at"))

    error = ""
    if video and exit_code == 0:
        message = "录像已停止并保存" if result == "stopped" else "录像完成"
    elif video:
        result, message = "failed", "录像异常中断，已录到的部分已保存"
        error = f"{message}，日志：{log_path}"
    elif result == "stopped" and not captured:
        result, message = "none", "录像还没开始就已停止"
    else:
        result, message = "failed", "录像失败，没有可用的录像文件"
        error = f"{message}，日志：{log_path}"

    status.update({
        "state": "error" if error else "stopped",
        "startup_state": "failed" if error else "stopped",
        "recording_active": False,
        "error_code": (status.get("error_code") or "RECORDING_FAILED") if error else "",
        "error_message": error,
        "last_record_result": result,
        "last_record_message": message,
        "last_record_path": mp4,
        "last_record_size_bytes": size,
    })
    if size > 0:
        sidecar = {
            "mp4_name": os.path.basename(mp4),
            "size_bytes": size,
            "result": result,
            "message": message,
            "finished_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
            "video_bitrate_kbps": env_int("RECORD_APP_VIDEO_BITRATE_KBPS"),
            "gop": env_int("RECORD_APP_VIDEO_GOP"),
        }
        sidecar.update({key: status[key] for key in SIDECAR_KEYS if key in status})
        sidecar.update(video or {})
        if files != [output]:
            sidecar["segments"] = [os.path.basename(path) for path in files]
            for key in ("output_duration", "output_nb_frames", "output_bit_rate"):
                sidecar.pop(key, None)  # 只是其中一段的数据，不能代表整个录像
        write_json(os.path.splitext(output)[0] + ".json", sidecar)
    return not error


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("starting", "finish", "refresh"))
    parser.add_argument("status_path")
    parser.add_argument("--log", default="", help="运行脚本的日志")
    parser.add_argument("--result", choices=("completed", "stopped"), default="completed")
    parser.add_argument("--exit-code", type=int, default=0)
    args = parser.parse_args()

    ok = True
    status = load(args.status_path)
    if args.command == "starting":
        status = {
            "state": "starting",
            "startup_state": "starting",
            "recording_active": False,
            "last_record_result": "running",
            "last_record_message": "录像启动中",
            "last_record_path": os.environ.get("RECORD_APP_LIVE_MUX_OUTPUT", ""),
            "record_profile": os.environ.get("RECORD_APP_RECORD_PROFILE", "unknown"),
            "video_width": env_int("RECORD_APP_VIDEO_WIDTH"),
            "video_height": env_int("RECORD_APP_VIDEO_HEIGHT"),
            "video_fps": env_int("RECORD_APP_VIDEO_FPS"),
        }
    elif args.command == "finish":
        ok = finish(status, args.log, args.result, args.exit_code)
    elif status.get("state") in BUSY_STATES or status.get("last_record_result") == "running":
        # 录像程序已经不在了，状态却还是“录像中”：监护进程没来得及收尾
        finish(status, args.log, args.result, 1)
    elif not status.get("state"):
        status.update(state="stopped", startup_state="stopped", last_record_result="none")
    update_device_info(status, args.status_path)
    write_json(args.status_path, status)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
