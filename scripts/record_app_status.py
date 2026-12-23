#!/usr/bin/env python3
"""写录像状态文件，由 record_app_control.sh 调用。

录像过程中 record_app 每秒写一次状态文件。这个脚本只在它没有运行时写：
  starting  启动录像之前，换掉上一次录像的内容
  standby   开始待机之前，保留上一次录像的结果
  finish    录像程序退出之后，检查 MP4 并写入结果，同时在 MP4 旁边生成同名的 .json 说明文件
  interrupted  录像中途出错之后：正在重试、放弃重试，或者重试时用户要求停止
  mark      录像过程中把当前分段和前一段标记为重点，不写状态文件
  refresh   查询状态时，更新磁盘和摄像头状态；上一次录像没来得及写结果（例如断电）时，检查每个分段并补写
"""
import argparse
import concurrent.futures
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
    "audio_enabled", "audio_status", "container", "capture_started_at", "recording_elapsed_ms", "startup_latency_ms", "preroll_ms",
    "actual_capture_width", "actual_capture_height", "actual_capture_fps", "actual_pixfmt", "fps_mismatch_warning",
    "time_warning",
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
    if os.path.getsize(mp4) == 0:
        return None
    command = ["ffprobe", "-v", "error", "-select_streams", "v:0", "-of", "json", "-show_entries",
               "stream=codec_name,width,height,avg_frame_rate,bit_rate,duration,nb_frames", mp4]
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=10, check=False)
        stream = json.loads(result.stdout)["streams"][0]
    except (OSError, subprocess.TimeoutExpired, ValueError, KeyError, IndexError):
        return None
    # ffprobe 把 bit_rate、nb_frames 这类整数写成字符串
    return {"output_" + key: int(value) if str(value).isdigit() else value for key, value in stream.items()}


def keep_path(segment):
    """重点标记文件：a_part003.mp4 -> a_part003.keep。循环覆盖时不删有标记的分段（见 StorageCleaner.cpp）。"""
    return os.path.splitext(segment)[0] + ".keep"


def mark(output):
    """按键时事件往往已经发生了一会儿，可能在前一段里，所以两段都标记。返回是否成功。"""
    segments = recorded_files(output)[-2:]
    for segment in segments:
        with open(keep_path(segment), "a", encoding="utf-8") as file:
            os.fsync(file.fileno())
        print("record_app_status: marked " + segment)
    if segments:
        folder = os.open(os.path.dirname(os.path.abspath(output)), os.O_RDONLY)
        os.fsync(folder)  # 新文件的名字也要写到磁盘
        os.close(folder)
    return bool(segments)


def active_output(path):
    """没有收尾的录像的路径，没有时返回空字符串。"""
    try:
        with open(path, encoding="utf-8") as file:
            return file.read().strip()
    except OSError:
        return ""


def finish(status, output, log_path, result, exit_code, check_all=False, standby=False):
    """根据录像文件和退出码得出结果，返回是否成功。check_all 表示检查每一个分段，
    standby 表示程序一直在待机，没有开始录像。"""
    files = recorded_files(output)
    size = sum(os.path.getsize(path) for path in files)
    mp4, video, bad = files[-1] if files else output, None, []
    if check_all:
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            videos = dict(zip(files, pool.map(probe, files)))
        bad = [path for path in files if not videos[path]]
        for path in files:
            if videos[path]:
                mp4, video = path, videos[path]
    else:
        # 前面的分段在切换时已经写完，中断只影响最后一段。从后往前找，最后一段刚开头就中断时用前一段的信息
        for path in reversed(files):
            video = probe(path)
            if video:
                mp4 = path
                break
            bad.insert(0, path)
    captured = bool(status.get("capture_started_at"))

    error = ""
    if video and exit_code == 0:
        message = "录像已停止并保存" if result == "stopped" else "录像完成"
    elif video:
        result, message = "failed", "录像异常中断，已录到的部分已保存"
        error = f"{message}，日志：{log_path}"
    elif result == "stopped" and not captured:
        result, message = "none", "录像还没开始就已停止"
    elif standby:
        result, message = "none", "待机预录异常中断"
        error = f"{message}，日志：{log_path}"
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
        "segment_count": len(files),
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
            sidecar["bad_segments"] = [os.path.basename(path) for path in bad]  # 无法播放的分段
            sidecar["kept_segments"] = [os.path.basename(path) for path in files if os.path.exists(keep_path(path))]
            for key in ("output_duration", "output_nb_frames", "output_bit_rate"):
                sidecar.pop(key, None)  # 只是其中一段的数据，不能代表整个录像
        write_json(os.path.splitext(output)[0] + ".json", sidecar)
    return not error


def interrupted(status, phase, restarts):
    """status 是中断时 finish 写好的结果。重试期间按“启动中”处理，这样可以用停止命令取消。"""
    status["restart_count"] = restarts
    status["recording_active"] = False
    if phase == "gave_up":
        status["error_message"] = f"重试多次仍不能继续录像。{status.get('error_message', '')}"
        return
    status.update(state="starting" if phase == "retrying" else "stopped", error_code="", error_message="")
    status["startup_state"] = status["state"]
    if phase == "retrying":
        status["last_record_message"] = "录像中断，正在重新开始"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("starting", "standby", "finish", "refresh", "mark", "interrupted"))
    parser.add_argument("status_path")
    parser.add_argument("--log", default="", help="运行脚本的日志")
    parser.add_argument("--active", default="", help="正在录像的标记文件，写完结果后删除")
    parser.add_argument("--standby", action="store_true", help="程序一直在待机，没有开始录像")
    parser.add_argument("--result", choices=("completed", "stopped"), default="completed")
    parser.add_argument("--snapshot", default="", help="录像中断时的状态文件")
    parser.add_argument("--phase", choices=("retrying", "gave_up", "cancelled"), default="retrying")
    parser.add_argument("--restarts", type=int, default=0)
    parser.add_argument("--exit-code", type=int, default=0)
    args = parser.parse_args()

    ok = True
    status = load(args.status_path)
    active = active_output(args.active)
    output = active or output_from_log(args.log)
    if args.command == "mark":
        return 0 if active and mark(active) else 1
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
    elif args.command == "standby":
        status.update(state="standby", startup_state="starting", recording_active=False, error_code="", error_message="")
        status.pop("capture_started_at", None)
    elif args.command == "interrupted":
        status = load(args.snapshot)
        interrupted(status, args.phase, args.restarts)
    elif args.command == "finish":
        ok = finish(status, output, args.log, args.result, args.exit_code, standby=args.standby)
    elif active and status.get("state") == "stopped":
        # 录像程序已经正常保存，只是监护进程没来得及检查文件
        result = status.get("last_record_result")
        finish(status, output, args.log, result if result in ("completed", "stopped") else args.result, 0, True)
    elif active or status.get("state") in BUSY_STATES or status.get("last_record_result") == "running":
        # 录像程序已经不在了，却没有收尾，例如断电。这时状态文件也可能已经损坏
        finish(status, output, args.log, args.result, 1, True)
    elif status.get("state") == "standby":
        status.update(state="stopped", startup_state="stopped")  # 待机程序已经不在了
    elif not status.get("state"):
        status.update(state="stopped", startup_state="stopped", last_record_result="none")
    update_device_info(status, args.status_path)
    write_json(args.status_path, status)
    if active and args.command not in ("starting", "standby", "interrupted"):
        os.unlink(args.active)  # 结果已经写到磁盘才能删
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
