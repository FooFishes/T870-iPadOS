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
    'native_gpu_dcvs': 'GPU 频率档位的记录',
}

# 函数会被 bl 直接调用，跳不到地址 0，所以给一个只返回固定值的实现，值的选取使调用者按“没有这个功能”处理
UNSUPPORTED = 0xe00002c7  # kIOReturnUnsupported
CONSTANTS = {
    'sheng_sched_has_active_gpu_render': (0, 'GPU 是否正在渲染'),
    # 以下由上游 GPU 驱动（drivers/Adreno740）引用
    'sheng_sched_note_gpu_client_thread': (0, '调度器对 GPU 程序线程的提示'),
    'native_pmap_user_mappings': (0, '诊断：释放内存时还有没有程序映射着它，0 是没有'),
    'iokit_physical_descriptor_close_notify': (5, 'XNU 补丁 gpupool-device-pager-close，失败时改为等映射释放'),
    'boot_log_export_put': (0xffffffff, '上游启动画面的日志导出，非 0 是没有保存'),
    # 直接由 GPU 显示画面需要 GopFramebuffer 的 NativeGOPPresenter，现在用的是它的 NativeLegacyDisplay
    'native_gop_handoff_call': (UNSUPPORTED, 'GPU 直接输出到屏幕'),
    'native_gop_handoff_memory': (0, 'GPU 可以直接写的屏幕内存，0 是没有'),
}


def main():
    out = ROOT / 'build/absent-symbols'
    out.mkdir(parents=True, exist_ok=True)
    objects = []
    bodies = {name: f'.set _{name}, 0' for name in ABSENT}
    bodies.update({name: f'.text\n.p2align 2\n_{name}:\nmovz x0, #{value & 0xffff:#x}\nmovk x0, #{value >> 16:#x}, lsl #16\nret'
                   for name, (value, _) in CONSTANTS.items()})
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
