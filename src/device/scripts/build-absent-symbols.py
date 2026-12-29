#!/usr/bin/env python3
"""为本机没有的可选接口生成地址为 0 的符号。

上游驱动以 weak_import 引用这些符号，并用“地址是否为空”判断对方是否存在。内核是静态链接，
ld64 不接受没有定义的弱引用，因此需要明确给出空地址。不能用变量代替：那样地址非空，
驱动会误以为功能可用。

每个符号单独成为归档里的一个目标文件。归档不强制加载，某个组件以后提供了真实定义时，
对应的目标文件不会被取用，也就不会重复定义。
"""
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import TRIPLE, check_object  # noqa: E402

ABSENT = {
    # XNU 10063 没有这三个回调点；ArmCpu 因此不安装 PSCI 休眠和下电
    'arm64_platform_sleep_hook': 'XNU 休眠回调',
    'arm64_platform_idle_enter_hook': 'XNU 空闲进入回调',
    'arm64_platform_idle_resume_hook': 'XNU 空闲恢复回调',
    # 由显示、电源、GPU 组件提供；未接入时 ArmCpu 按“亮屏、未休眠、GPU 空闲”处理
    'native_legacy_panel_off': 'GopFramebuffer：面板是否关闭',
    'native_external_display_active': '外接显示器是否启用',
    'sheng_system_sleeping': '系统是否正在休眠',
}

# 函数会被 bl 直接调用，跳不到地址 0。只有“存在且返回真”才起作用的查询函数，返回 false 与不存在等价
FALSE_QUERIES = {
    'sheng_sched_has_active_gpu_render': 'GPU 是否正在渲染',
}


def main():
    out = ROOT / 'build/absent-symbols'
    out.mkdir(parents=True, exist_ok=True)
    objects = []
    bodies = {name: f'.set _{name}, 0' for name in ABSENT}
    bodies.update({name: f'.text\n.p2align 2\n_{name}:\nmov w0, #0\nret' for name in FALSE_QUERIES})
    for name, body in bodies.items():
        source, target = out / f'{name}.s', out / f'{name}.o'
        source.write_text(f'.globl _{name}\n{body}\n')
        subprocess.run(['clang', '-target', TRIPLE, '-c', source, '-o', target], check=True)
        check_object(target.read_bytes(), target.name)
        objects.append(target)
    archive = out / 'libAbsentSymbols.a'
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
    print(f'{archive}：{len(objects)} 个符号')


if __name__ == '__main__':
    main()
