#!/usr/bin/env python3
"""读取设置文件，由 record_app_control.sh 调用。

用法：read_settings.py [--quiet] <文件>
输出“键=值”，每项以 \\0 结尾；同一个键写了多次时以最后一次为准。
文件不存在或某一行写错时只提示，其余照常输出；--quiet 表示不提示。

按键程序由 systemd 启动，用 EnvironmentFile 读同一个文件，所以引号和反斜杠的规则与它相同
（按开发板的 systemd 245：双引号里只有 \\" 是转义，其他反斜杠原样保留）。
唯一的区别是引号里不能换行：漏写一个引号时，只丢掉这一行。
"""
import re
import sys


def parse_value(text):
    """返回值；引号没有成对时抛出 ValueError。行尾的 # 不是注释，和 systemd 一样算作值的一部分。"""
    value = ""
    text = text.strip()
    while text:
        if text[0] == "'":
            match = re.match(r"'([^']*)'", text)
        elif text[0] == '"':
            match = re.match(r'"((?:[^"\\]|\\.)*)"', text)
        else:
            return value + re.sub(r"\\(.)", r"\1", text)
        if not match:
            raise ValueError("unclosed quote")
        part = match.group(1)
        value += part if text[0] == "'" else re.sub(r"\\(.)", lambda m: '"' if m.group(1) == '"' else m.group(0), part)
        text = text[match.end():].lstrip()
    return value


def parse(text, warn):
    settings = {}
    lines = enumerate(re.split(r"[\r\n]", text.replace("\r\n", "\n")), 1)
    for number, line in lines:
        line = line.strip()
        if not line or line[0] in "#;":
            continue
        while line.endswith("\\"):  # 续行
            line = line[:-1] + next(lines, (0, ""))[1]
        name, equals, value = line.partition("=")
        name = name.strip()
        try:
            if not equals or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name) or "\0" in value:
                raise ValueError("expected KEY=VALUE")
            settings[name] = parse_value(value)
        except ValueError as error:
            warn("line %d ignored: %s" % (number, error))
    return settings


def main():
    quiet = sys.argv[1] == "--quiet"
    path = sys.argv[-1]

    def warn(message):
        if not quiet:
            print("read_settings: %s: %s" % (path, message), file=sys.stderr)

    try:
        with open(path, encoding="utf-8", errors="surrogateescape", newline="") as file:
            text = file.read()
    except OSError as error:
        warn("%s, using defaults" % error.strerror)
        return
    for name, value in parse(text, warn).items():
        sys.stdout.buffer.write(("%s=%s\0" % (name, value)).encode("utf-8", "surrogateescape"))


if __name__ == "__main__":
    main()
