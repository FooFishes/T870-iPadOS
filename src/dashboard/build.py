"""从仓库文档生成 data.json，供 index.html 使用。用法：python src/dashboard/build.py"""
import json, re, tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DOCS = [("readme", "README.md", "项目说明"), ("progress", "PROGRESS.md", "计划与完成情况"),
        ("features", "FEATURES.md", "功能对照表"), ("issues", "KNOWN_ISSUES.md", "已知问题"),
        ("hardware", "t870/hardware.md", "本机硬件实测"), ("t870", "t870/README.md", "本机资料目录"),
        ("ref", "ref/README.md", "参考仓库索引"), ("ref-t870", "ref/t870-hardware.md", "他人的 T870 资料"),
        ("third-party", "third-party/README.md", "第三方文件说明"), ("src", "src/README.md", "代码目录说明"),
        ("device", "src/device/README.md", "设备层说明"), ("uefi", "src/uefi/README.md", "UEFI 说明"), ("remote", "src/remote/README.md", "远程调试"), ("kernel", "src/kernel/README.md", "内核构建说明")]
read = lambda p: (ROOT / p).read_text(encoding="utf-8")
plain = lambda s: re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", s).replace("**", "").replace("`", "").strip()


def section(md, title):
    m = re.search(rf"^## {re.escape(title)}[^\n]*\n(.*?)(?=^## |\Z)", md, re.S | re.M)
    if not m:
        raise SystemExit(f"找不到章节：{title}")
    return m[1]


def tables(text):
    out = []
    for block in re.findall(r"(?:^\|.*\n?)+", text, re.M):
        rows = [[plain(c) for c in r.strip().strip("|").split("|")] for r in block.strip().splitlines()]
        out.append(rows[2:])
    return out


prog, hw = read("PROGRESS.md"), read("t870/hardware.md")
phases = []
for title, body in re.findall(r"^## \d+\. ([^\n]+)\n(.*?)(?=^## |\Z)", prog, re.S | re.M):
    phases.append({"title": title, "tasks": [{"done": d == "x", "skip": d == "-", "text": plain(t)}
                                             for d, t in re.findall(r"^- \[([ x-])\] (.+)$", body, re.M)]})
mem = tables(section(hw, "内存"))
STATUS = {"✅": "ok", "🟡": "part", "🔧": "doing", "⬜": "todo", "➖": "na"}
features = []
for title, body in re.findall(r"^## ([^\n]+)\n(.*?)(?=^## |\Z)", read("FEATURES.md"), re.S | re.M):
    # 有的表没有“硬件”一列
    rows = [r if len(r) == 4 else [r[0], "", *r[1:]] for r in tables(body)[0]]
    features.append({"title": title, "items": [{"name": n, "hw": h.strip("–"), "status": STATUS[s], "note": t} for n, h, s, t in rows]})
issues = []
for group, body in re.findall(r"^## ([^\n]+)\n(.*?)(?=^## |\Z)", read("KNOWN_ISSUES.md"), re.S | re.M):
    for title, text in re.findall(r"^### ([^\n]+)\n(.*?)(?=^### |\Z)", body, re.S | re.M):
        issues.append({"group": group, "title": plain(title), "fixed": group == "已修复",
                       "points": [[plain(a), plain(b)] for a, b in re.findall(r"^- \*\*([^*]+)\*\*：(.+)$", text, re.M)]})
files = []
for d in ("t870", "third-party"):
    for f in tomllib.loads(read(f"{d}/MANIFEST.toml"))["file"]:
        files.append({"dir": d, "path": f["path"], "status": f["status"], "size": f.get("size"),
                      "note": f.get("description") or f.get("source", "")})
data = {
    "updated": re.search(r"更新日期：(\S+)", prog)[1],
    "phases": phases,
    "version": re.search(r"真机版本 (v\d+)", read("FEATURES.md"))[1], "features": features, "issues": issues,
    # 日期、加粗的标题（可能没有）、正文
    "log": [[a, plain(b or ""), plain(c)] for a, b, c in
            re.findall(r"^- \*\*([\d-]+)\*\*：(?:\*\*(.+?)\*\*)?(.*)$", section(prog, "记录"), re.M)],
    "specs": tables(section(hw, "设备"))[0], "software": tables(section(hw, "软件状态"))[0],
    "memory": [[int(x, 16) for x in r] for r in mem[0]], "refTop": int(mem[1][0][2], 16),
    "parts": [[r[1], int(r[2]), int(r[3])] for r in tables(section(hw, "分区"))[0]],
    "files": files,
    "docs": [{"id": i, "path": p, "title": t, "md": read(p)} for i, p, t in DOCS],
}
out = Path(__file__).with_name("data.json")
out.write_text(json.dumps(data, ensure_ascii=False, indent=1), encoding="utf-8", newline="\n")
n = sum(not t["skip"] for p in phases for t in p["tasks"])
print(f"{sum(t['done'] for p in phases for t in p['tasks'])}/{n} 项完成，{len(files)} 个文件条目，{len(DOCS)} 篇文档 -> {out}")
