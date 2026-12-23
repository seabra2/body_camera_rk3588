"""从 CRPD 数据集中只下载需要的黄牌和双层车牌图片，不用下载完整的 19 GB。

用法：python fetch_crpd.py labels 目录              下载测试集和验证集的标注，打印各类车牌数量
      python fetch_crpd.py images 目录 列表.txt     下载列表中的图片（crpd.py 生成）

数据来源：https://github.com/yxgong0/CRPD 给出的 Google Drive 链接。仓库没有写许可证，图片只在本地使用，不要公开。
zip 文件的目录在末尾，每个文件单独压缩，所以用 HTTP 分段请求就能只取其中几个。需要 curl。
"""
import os
import re
import struct
import subprocess
import sys
import zlib
from concurrent.futures import ThreadPoolExecutor

FILE_ID = "1IVWwG2LcdwaaD5rJXL-VEQgI3xozoHR7"  # CRPD_all.zip
WANTED = re.compile(r"CRPD_(single|double|multi)/(test|val)/(images|labels)/[^/]+\.(jpg|txt)")


def curl(*arguments):
    for _ in range(5):
        result = subprocess.run(["curl", "-sfL", "--speed-limit", "1000", "--speed-time", "60", *arguments], stdout=subprocess.PIPE)
        if result.returncode == 0:
            return result.stdout
    sys.exit("下载失败，网络恢复后重新运行即可")


class RemoteZip:
    def __init__(self, cache):
        """cache：压缩包的目录有 8 MB，下载后存到这个文件，下次不用再下载。"""
        page = curl("https://drive.google.com/uc?export=download&id=" + FILE_ID).decode("utf-8", "replace")
        uuid = re.search(r'name="uuid" value="([^"]*)"', page)
        if not uuid:
            sys.exit("没有拿到 Google Drive 的下载确认页")
        self.url = "https://drive.usercontent.google.com/download?id=%s&export=download&confirm=t&uuid=%s" % (FILE_ID, uuid.group(1))
        if not os.path.exists(cache):
            header = curl("-D", "-", "-o", os.devnull, "-r", "0-0", self.url).decode("latin-1")
            total = int(re.findall(r"(?i)content-range: bytes \d+-\d+/(\d+)", header)[-1])
            tail = self.read(total - 66000, 66000)
            end = tail.rfind(b"PK\x06\x06")  # 大于 4 GB 的 zip64 格式
            size, offset = struct.unpack("<QQ", tail[end + 40:end + 56])
            directory = self.read(offset, size)
            with open(cache + ".tmp", "wb") as file:
                file.write(directory)
            os.replace(cache + ".tmp", cache)
        with open(cache, "rb") as file:
            self.files = self.parse_directory(file.read())

    def read(self, offset, size):
        data = curl("-r", "%d-%d" % (offset, offset + size - 1), self.url)
        if len(data) != size:
            sys.exit("收到的数据长度不对")
        return data

    @staticmethod
    def parse_directory(data):
        files, position = {}, 0
        while data[position:position + 4] == b"PK\x01\x02":
            method, = struct.unpack("<H", data[position + 10:position + 12])
            crc, packed, size, name_size, extra_size, comment_size = struct.unpack("<IIIHHH", data[position + 16:position + 34])
            offset, = struct.unpack("<I", data[position + 42:position + 46])
            name = data[position + 46:position + 46 + name_size].decode("utf-8")
            extra = data[position + 46 + name_size:position + 46 + name_size + extra_size]
            while offset == 0xFFFFFFFF and extra:  # 超过 4 GB 的位置放在附加字段里
                kind, length = struct.unpack("<HH", extra[:4])
                if kind == 1:
                    skip = 8 * ((size == 0xFFFFFFFF) + (packed == 0xFFFFFFFF))
                    offset, = struct.unpack("<Q", extra[4 + skip:12 + skip])
                extra = extra[4 + length:]
            if WANTED.fullmatch(name):
                files[name] = (offset, packed, size, method, crc)
            position += 46 + name_size + extra_size + comment_size
        return files

    def fetch(self, names, folder):
        """位置相邻的文件合并成一次请求。已经下载的跳过。"""
        names = sorted((name for name in names if not os.path.exists(os.path.join(folder, name))), key=lambda n: self.files[n][0])
        groups = []
        for name in names:
            offset, packed = self.files[name][:2]
            end = offset + packed + 1024  # 1024：给文件自己的头部留余量
            if groups and offset - groups[-1][1] < 4096 and end - groups[-1][0] < 8000000:
                groups[-1][1] = end
                groups[-1][2].append(name)
            else:
                groups.append([offset, end, [name]])
        with ThreadPoolExecutor(4) as pool:
            list(pool.map(lambda group: self.save(group, folder), groups))

    def save(self, group, folder):
        start, end, names = group
        data = self.read(start, end - start)
        for name in names:
            offset, packed, size, method, crc = self.files[name]
            header = offset - start
            name_size, extra_size = struct.unpack("<HH", data[header + 26:header + 30])
            begin = header + 30 + name_size + extra_size
            content = data[begin:begin + packed]
            if method == 8:
                content = zlib.decompress(content, -15)
            if len(content) != size or zlib.crc32(content) != crc:
                sys.exit("校验不通过：" + name)
            path = os.path.join(folder, name)  # 名字已经用 WANTED 检查过，不会写到目录外面
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path + ".tmp", "wb") as file:
                file.write(content)
            os.replace(path + ".tmp", path)


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ("labels", "images") or len(sys.argv) != (3 if sys.argv[1] == "labels" else 4):
        sys.exit(__doc__)
    folder = sys.argv[2]
    os.makedirs(folder, exist_ok=True)
    remote = RemoteZip(os.path.join(folder, "directory.bin"))
    if sys.argv[1] == "labels":
        remote.fetch([name for name in remote.files if name.endswith(".txt")], folder)
        return
    with open(sys.argv[3], encoding="utf-8") as file:
        names = [os.path.relpath(line, folder).replace(os.sep, "/") for line in file.read().split("\n") if line]
    print("共 %d 张，%.1f MB" % (len(names), sum(remote.files[name][1] for name in names) / 1e6))
    remote.fetch(names, folder)


if __name__ == "__main__":
    main()
