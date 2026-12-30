"""把平板厂商文件里的传感器数据变成 C 源文件（struct sensor，见 Sensor.h）。没有这些文件时生成一张空表。

文件是高通的参数格式（文件头 QTI Chromatix）：一张符号表，每项 72 字节，记录名字、位置和长度；后面是数据，每个数 8 个字节，
互相用符号表里的序号引用。各个数的含义由名字、已知的数值（识别号、寄存器地址、分辨率）和高通公开的相机驱动对照得出。
"""
import struct

FILES = {'s5k4ha': 'com.samsung.sensormodule.1_lsi_s5k4ha.bin', 's5k5e9': 'com.samsung.sensormodule.2_lsi_s5k5e9yu05.bin'}
# 接线来自设备树的 qcom,cam-sensor1 和 qcom,cam-sensor2；mode 是选用的分辨率序号。第三个镜头（S5K3M5）需要对焦，还没有做
WIRING = {
    's5k5e9': dict(controller=1, master=0, phy=2, clock=1, clock_pin=95, reset_pin=78, analog_pin=42, io_pin=37, position=1, mode=2),
    's5k4ha': dict(controller=0, master=1, phy=3, clock=2, clock_pin=96, reset_pin=30, analog_pin=38, io_pin=37, position=2, mode=5),
}
BAYER = {0: 3, 1: 2, 2: 1, 3: 0}                               # 高通的编号从 BGGR 开始，CameraAbi.h 从 RGGB 开始
STRAIGHT_LANES = 0x3210


class Module:
    def __init__(self, data):
        self.data = data
        if data[:13] != b'QTI Chromatix':
            raise SystemExit('不是高通的相机参数文件')
        at, count = struct.unpack_from('<2I', data, 0x98)
        sections = [struct.unpack_from('<3Q', data, at + 24 * i)[1:] for i in range(count)]
        (table, size), (self.start, _) = sections[:2]
        self.symbols = {}
        for entry in range(table, table + size, 72):
            number, name = struct.unpack_from('<Q32s', data, entry)
            self.symbols[number] = (name.split(b'\0')[0].decode(), *struct.unpack_from('<2Q', data, entry + 56))

    def words(self, number, name=None):
        found, offset, size = self.symbols[number]
        if name and found != name:
            raise SystemExit(f'第 {number} 项是 {found}，不是 {name}')
        return struct.unpack_from(f'<{size // 8}Q', self.data, self.start + offset)

    def one(self, name):
        return next(number for number, symbol in self.symbols.items() if symbol[0] == name)

    def writes(self, number):
        """寄存器表。每项 10 个数，数据和延时在别的符号里；数据可以有多个，写到连续的地址。"""
        words, result = self.words(number, 'regSetting'), []
        for at in range(0, len(words), 10):
            _, _, address, count, data, address_type, data_type, operation, delays, delay = words[at:at + 10]
            if address_type != 2 or data_type not in (1, 2) or operation:
                continue                                       # 空项
            wait = self.words(delay, 'delayUs')[0] if delays else 0
            values = self.words(data, 'registerData')[:count]
            for i, value in enumerate(values):
                result.append((address + i * data_type, value, data_type, -(-wait // 1000) if i == len(values) - 1 else 0))
        return result

    def power(self, number, on):
        """上电或断电的步骤：(种类, 电平, 之后等待的毫秒数)。电平只对复位引脚有意义，供电和时钟在上电表里一律打开。"""
        words = self.words(number, 'powerSetting')
        return [(words[at], words[at + 1] if words[at] == 12 else int(on), words[at + 2]) for at in range(0, len(words), 3)]


def describe(name, data, wiring):
    m = Module(data)
    head = m.words(1, 'sensorDriverData')
    identity = head[5:10]                                      # 地址，寄存器地址宽度，数据宽度，识别号寄存器，识别号
    if identity[1:4] != (2, 2, 0):
        raise SystemExit(f'{name}：识别号的读法与预期不同 {identity}')
    resolutions, record = m.words(m.one('resolutionData')), 35
    v = resolutions[wiring['mode'] * record:][:record]
    stream = m.words(v[2], 'streamConfiguration')
    if stream[1] != 0x2b or m.words(m.one('laneAssign'))[0] != STRAIGHT_LANES:
        raise SystemExit(f'{name}：不是 RAW10，或数据线没有按顺序接')
    line_length, frame_lines, clock, rate, lanes, settle = v[3], v[4], v[7], struct.unpack('<d', struct.pack('<Q', v[10]))[0], v[11], v[14]
    limits = head.index(0x4030000000000000)                    # 最大模拟增益 16.0，后面隔三项是曝光的余量
    commands = [number for number, symbol in m.symbols.items() if symbol[0] == 'regSetting' and symbol[2] == 80]
    setup = m.words(m.one('initSettings'))[2]
    mode = m.writes(v[19])
    registers = {}
    for address, value, size, _ in mode:
        for i in range(size):
            registers[address + i] = value >> 8 * (size - 1 - i) & 0xff
    pair = lambda address: registers[address] << 8 | registers[address + 1]
    width, height = pair(0x34c), pair(0x34e)
    # 总行数由驱动在开始时写入，表里的可能略有不同（S5K4HA 是 0x9d4，说明里是 0x9e2）
    if abs(pair(0x340) - frame_lines) > 32 or pair(0x342) != line_length:
        raise SystemExit(f'{name}：寄存器表与说明里的行长、行数不同')
    sequences = [number for number, symbol in m.symbols.items() if symbol[0] == 'powerSetting'][:2]
    return dict(name=name, id=identity[4], slave=identity[0] >> 1, lanes=lanes, settle=settle, bayer=BAYER[m.words(m.one('resolutionInfo'))[0]],
                margin=head[limits + 4], width=width, height=height, line_length=line_length, frame_lines=frame_lines,
                frame_lines_30=max(frame_lines, round(frame_lines * rate / 30)), line_ns=round(1e9 / (rate * frame_lines)), lane_mbps=clock * 10 // lanes // 1000000,
                gain_max=int(struct.unpack('<d', struct.pack('<Q', head[limits]))[0] * 32),
                on=m.power(sequences[0], True), off=m.power(sequences[1], False), setup=m.writes(setup), mode_table=mode,
                start=m.writes(commands[0]), stop=m.writes(commands[1]), **{k: w for k, w in wiring.items() if k != 'mode'})


def generate(folder):
    """返回 (C 源文件, 说明)。"""
    lines, table, notes = ['#include "Sensor.h"'], [], []
    for name, wiring in WIRING.items():
        path = folder / FILES[name]
        if not path.is_file():
            notes.append(f'{name}：没有 {path}')
            continue
        s = describe(name, path.read_bytes(), wiring)
        for key in ('setup', 'mode_table', 'start', 'stop'):
            lines.append(f'static const struct sensor_write {name}_{key}[] = {{' + ', '.join('{0x%x, 0x%x, %d, %d}' % w for w in s[key]) + '};')
        for key in ('on', 'off'):
            lines.append(f'static const struct sensor_power {name}_{key}[] = {{' + ', '.join('{%d, %d, %d}' % step for step in s[key]) + '};')
        plain = ('id', 'slave', 'controller', 'master', 'phy', 'clock', 'clock_pin', 'reset_pin', 'analog_pin', 'io_pin', 'position', 'lanes', 'settle', 'bayer',
                 'margin', 'width', 'height', 'line_length', 'frame_lines', 'frame_lines_30', 'line_ns', 'lane_mbps', 'gain_max')
        fields = [f'.name = "{name}"'] + [f'.{key} = {s[key]}' for key in plain]
        fields += [f'.{key} = {name}_{key}, .{key}_count = {len(s[key])}' for key in ('on', 'off', 'setup', 'start', 'stop')]
        fields.append(f'.mode = {name}_mode_table, .mode_count = {len(s["mode_table"])}')
        table.append('  {' + ', '.join(fields) + '},')
        notes.append(f'{name}：识别号 {s["id"]:#x}，{s["width"]}×{s["height"]}，{s["lanes"]} 条数据线各 {s["lane_mbps"]} Mbit/s，寄存器 {len(s["setup"])} + {len(s["mode_table"])} 项')
    lines += ['const struct sensor camera_sensors[] = {', *(table or ['  {0},']), '};', f'const unsigned camera_sensor_count = {len(table)};']
    return '\n'.join(lines) + '\n', notes


if __name__ == '__main__':
    import sys
    from pathlib import Path
    source, notes = generate(Path(sys.argv[1]))
    print('\n'.join(notes), file=sys.stderr)
    print(source, end='')
