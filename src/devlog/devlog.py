"""执行命令并留存日志，同时提供本机实时查看页面。

  python src/devlog/devlog.py run "标题" <<'EOF'      执行 stdin 里的 bash 脚本，返回其退出码
  python src/devlog/devlog.py serve                   打开 http://127.0.0.1:8870

每次执行在 t870/logs/<日期>/ 下生成三个文件：.sh 脚本、.log 输出（带时间）、.json 状态。
"""
import json, os, re, shutil, subprocess, sys, threading, time
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

LOGS = Path(__file__).resolve().parents[2] / "t870" / "logs"
PORT = 8870
STALE = 15  # 运行中的任务每 2 秒更新一次状态文件，超过这个秒数视为中断
SERIAL = re.compile(r"\bR(?=[0-9A-Z]*\d[0-9A-Z]*\d)[0-9][0-9A-Z]{9}\b")  # 三星序列号
redact = lambda s: SERIAL.sub("<序列号>", s)


def decode(raw):
    """逐行识别编码：wsl.exe 的提示是 UTF-16LE，部分 Windows 程序是 GBK，其余为 UTF-8。"""
    raw = raw.lstrip(b"\0")  # UTF-16 按 \n 切行后，换行符的后半个字节会落到下一行开头
    if b"\0" in raw:
        raw = raw.removesuffix(b"\n")
        return raw[: len(raw) // 2 * 2].decode("utf-16-le", "replace").rstrip("\r\n")
    for enc in ("utf-8", "gb18030"):
        try:
            return raw.decode(enc).rstrip("\r\n")
        except UnicodeDecodeError:
            pass
    return raw.decode("utf-8", "replace").rstrip("\r\n")


def save(path, meta):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(meta, ensure_ascii=False, indent=1), encoding="utf-8")
    for _ in range(20):  # 页面正在读取时，Windows 会短暂拒绝替换
        try:
            return tmp.replace(path)
        except PermissionError:
            time.sleep(0.05)
    tmp.replace(path)


def find_bash():
    git = Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "Git/bin/bash.exe"
    found = shutil.which("bash")
    if os.name == "nt" and (not found or "system32" in found.lower() or "windowsapps" in found.lower()):
        return str(git)  # System32 里的 bash 是 WSL，看不到 Windows 的 adb
    return found


def run(title):
    script = sys.stdin.buffer.read().decode("utf-8")
    now = datetime.now()
    day = LOGS / f"{now:%Y-%m-%d}"
    day.mkdir(parents=True, exist_ok=True)
    slug = re.sub(r"[^\w]+", "-", title).strip("-")[:40]
    base = day / f"{now:%H%M%S}-{slug}"
    n = 2
    while base.with_suffix(".json").exists():
        base = day / f"{now:%H%M%S}-{slug}-{n}"
        n += 1
    sh, log, js = (base.with_suffix(x) for x in (".sh", ".log", ".json"))
    sh.write_text(redact(script), encoding="utf-8", newline="\n")
    meta = {"title": title, "start": time.time(), "end": None, "exit": None}
    save(js, meta)
    done = threading.Event()

    def beat():
        while not done.wait(2):
            os.utime(js)

    proc = subprocess.Popen([find_bash(), "-s"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env={**os.environ, "WSL_UTF8": "1", "PYTHONUTF8": "1"})
    # 整段包进花括号，bash 会先读完再执行，adb 等命令就不会吃掉后面的脚本
    proc.stdin.write(("{\n" + script + "\n} </dev/null\n").encode("utf-8"))
    proc.stdin.close()
    threading.Thread(target=beat, daemon=True).start()
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    with log.open("w", encoding="utf-8", newline="\n") as f:
        for raw in proc.stdout:
            line = redact(decode(raw))
            f.write(f"{datetime.now():%H:%M:%S} {line}\n")
            f.flush()
            print(line, flush=True)
    code = proc.wait()
    done.set()
    save(js, {**meta, "end": time.time(), "exit": code})
    return code


def entries():
    out = []
    for js in LOGS.glob("*/*.json"):
        try:
            m = json.loads(js.read_text(encoding="utf-8"))
            stale = time.time() - js.stat().st_mtime > STALE
        except (OSError, ValueError):
            continue
        state = "imported" if m.get("imported") else "running" if m["end"] is None else "ok" if m["exit"] == 0 else "failed"
        if state == "running" and stale:
            state = "lost"
        out.append({"id": f"{js.parent.name}/{js.stem}", "state": state, **m})
    return sorted(out, key=lambda m: m["start"], reverse=True)


device = {"at": 0.0, "state": "none"}
device_lock = threading.Lock()


def device_state():
    """只返回连接状态，不返回序列号。结果缓存 3 秒。"""
    with device_lock:
        if time.time() - device["at"] > 3:
            try:
                out = subprocess.run(["adb", "devices"], capture_output=True, text=True, timeout=5).stdout
                rows = [x.split("\t") for x in out.splitlines()[1:] if "\t" in x]
                device["state"] = rows[0][1].strip() if rows else "none"
            except (OSError, subprocess.TimeoutExpired):
                device["state"] = "unknown"
            device["at"] = time.time()
        return device["state"]


class Handler(BaseHTTPRequestHandler):
    def send(self, body, kind="application/json"):
        self.send_response(200)
        self.send_header("Content-Type", kind + "; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.headers.get("Host", "").split(":")[0] not in ("127.0.0.1", "localhost"):
            return self.send_error(403)  # 防止其他网站借域名解析读取本机日志
        url = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        if url.path == "/":
            return self.send(Path(__file__).with_name("index.html").read_bytes(), "text/html")
        if url.path == "/api/list":
            return self.send(json.dumps({"device": device_state(), "runs": entries()}, ensure_ascii=False).encode())
        if url.path == "/api/log" and q.get("id") in {m["id"] for m in entries()}:
            base = LOGS / q["id"]
            sh, log = base.parent / (base.name + ".sh"), base.parent / (base.name + ".log")
            at = max(0, int(q.get("at", 0)))
            data = b""
            if log.exists():
                with log.open("rb") as f:
                    f.seek(at)
                    data = f.read(2_000_000)
                data = data[: data.rfind(b"\n") + 1]  # 只发完整的行
            body = {"text": data.decode("utf-8", "replace"), "at": at + len(data)}
            if at == 0:
                body["script"] = sh.read_text(encoding="utf-8") if sh.exists() else ""
            return self.send(json.dumps(body, ensure_ascii=False).encode())
        self.send_error(404)

    def log_message(self, *a):
        pass


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "run":
        sys.exit(run(sys.argv[2]))
    if sys.argv[1:] == ["serve"]:
        print(f"http://127.0.0.1:{PORT}", flush=True)
        ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
    sys.exit(__doc__)
