#!/usr/bin/env python3
"""检查并准备要装进 iPadOS 的 .ipa，只处理没有 FairPlay 加密的应用（开源或自编译）。

  ipa.py inspect 应用.ipa                 读出名称、标识、版本、大小，并判断能否安装
  ipa.py stage   应用.ipa 输出目录        解包、校验、算出 CDHash，生成可装入数据卷的内容
  ipa.py module  输出.trustcache 应用.ipa…  只输出一份信任列表模块，交给 src/uefi/build.sh 的
                                          --owner-trust-cache，在启动时（内核锁定内存之前）装入
  ipa.py selftest                         用合成的 Mach-O 自测（无需 iPhone SDK）

能安装的条件：主程序和每个框架、插件都有 SHA-256 代码签名（Xcode、ld 的临时签名都算），
且主二进制、框架或扩展里没有一处 LC_ENCRYPTION_INFO_64 的 cryptid=1（FairPlay 加密）。
加密的应用一律拒绝，不做解密；不碰 App Store、不登录账号。

CDHash 的算法与 src/metal/trust.py 一致：取代码目录（Code Directory）SHA-256 的前 20 字节。
这些 CDHash 作为启动时的工程信任列表模块装入内核（见 src/apps/README.md 与 src/uefi/build.sh），
AMFI 据此按普通应用放行；设备锁定后无法再加，所以要在构建启动镜像时就确定。
"""
import hashlib
import json
import plistlib
import struct
import sys
import zipfile
from pathlib import Path

PAGE = 16384                       # 与内核页大小一致，见 pages-16k.patch
HASH_SHA256 = 2
CDHASH_LEN = 20                    # 信任列表条目里的 CDHash 长度（kTCEntryHashSize）

# Mach-O
MH_MAGIC_64, MH_CIGAM_64 = 0xfeedfacf, 0xcffaedfe
FAT_MAGIC, FAT_CIGAM = 0xcafebabe, 0xbebafeca
CPU_ARM64 = 0x0100000c
LC_CODE_SIGNATURE = 0x1d
LC_ENCRYPTION_INFO = 0x21
LC_ENCRYPTION_INFO_64 = 0x2c

# 代码签名的超级块（SuperBlob）
CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0
CSMAGIC_CODEDIRECTORY = 0xfade0c02
CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171     # XML plist 授权
CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xfade7172

# 授权（entitlements）策略：第三方应用的授权要限制在普通 App Store 应用的范围内，
# 不给平台特权。凡是这些键或前缀，一律拒绝安装（宁可不装，也不给特权）。
FORBIDDEN_ENT_EXACT = {
    'platform-application',
    'com.apple.private.security.no-container',
    'com.apple.private.security.container-required',
    'task_for_pid-allow',
    'run-unsigned-code',
}
FORBIDDEN_ENT_PREFIX = (
    'com.apple.private.',
    'com.apple.security.exception.',
    'com.apple.developer.kernel.',
    'com.apple.rootless.',
    'com.apple.system-task-ports',
)


class Refuse(Exception):
    """不能安装的原因，给使用者看。"""


# ---------------------------------------------------------------------------
# Mach-O 解析

def macho_slices(data):
    """返回文件里每个 Mach-O 分片的 (偏移, 长度)。瘦文件一个，胖文件按 fat header 列出。"""
    if len(data) < 4:
        return []
    magic, = struct.unpack_from('>I', data, 0)
    if magic in (FAT_MAGIC, FAT_CIGAM):
        count, = struct.unpack_from('>I', data, 4)
        out = []
        for i in range(count):
            # fat_arch: cputype, cpusubtype, offset, size, align
            _, _, off, size, _ = struct.unpack_from('>5I', data, 8 + 20 * i)
            out.append((off, size))
        return out
    le, = struct.unpack_from('<I', data, 0)
    if le in (MH_MAGIC_64, MH_CIGAM_64) or magic in (MH_MAGIC_64, MH_CIGAM_64):
        return [(0, len(data))]
    return []


def is_macho(data):
    return bool(macho_slices(data))


def parse_macho(data, off, size):
    """解析一个 64 位 Mach-O 分片，返回 dict：是否 arm64、是否 cryptid=1、代码签名位置。"""
    magic, = struct.unpack_from('<I', data, off)
    if magic != MH_MAGIC_64:
        # 只处理 64 位小端；32 位 iOS 程序本项目不支持
        return {'arm64': False, 'cryptid': False, 'sig': None, 'size': size}
    cpu, _, _, ncmds, _, _, _ = struct.unpack_from('<7I', data, off + 4)
    at = off + 32
    info = {'arm64': cpu == CPU_ARM64, 'cryptid': False, 'sig': None, 'size': size}
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', data, at)
        if cmd in (LC_ENCRYPTION_INFO, LC_ENCRYPTION_INFO_64):
            cryptid, = struct.unpack_from('<I', data, at + 16)
            if cryptid != 0:
                info['cryptid'] = True
        elif cmd == LC_CODE_SIGNATURE:
            sigoff, sigsize = struct.unpack_from('<2I', data, at + 8)
            info['sig'] = (off + sigoff, sigsize)
        at += cmdsize
    return info


def code_directories(data, sig_off):
    """从代码签名超级块里取出所有 Code Directory 的 (偏移, 长度, 摘要类型, 页大小, codeLimit)。"""
    magic, _, count = struct.unpack_from('>3I', data, sig_off)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE:
        raise Refuse('代码签名格式不对（不是嵌入式超级块）')
    found = {'cd': [], 'ent': None}
    for i in range(count):
        _, blob_off = struct.unpack_from('>2I', data, sig_off + 12 + 8 * i)
        start = sig_off + blob_off
        blob_magic, blob_len = struct.unpack_from('>2I', data, start)
        if blob_magic == CSMAGIC_CODEDIRECTORY:
            # CodeDirectory：hashOffset(16) ... hashSize/hashType/.../pageSize 在 36 字节处
            hashes, = struct.unpack_from('>I', data, start + 16)
            n_special, n_code = struct.unpack_from('>2I', data, start + 24)
            code_limit, = struct.unpack_from('>I', data, start + 32)
            hsize, htype, _, psize = struct.unpack_from('4B', data, start + 36)
            found['cd'].append({
                'start': start, 'len': blob_len, 'htype': htype, 'hsize': hsize,
                'page': 1 << psize if psize else 0, 'hashes': start + hashes,
                'n_code': n_code, 'n_special': n_special, 'code_limit': code_limit})
        elif blob_magic == CSMAGIC_EMBEDDED_ENTITLEMENTS:
            found['ent'] = data[start + 8:start + blob_len]
    return found


def cdhash_of(data, off, size, verify=True):
    """返回一个 Mach-O 分片的 (CDHash, 授权 plist 或 None)。没有 SHA-256 签名就抛 Refuse。"""
    info = parse_macho(data, off, size)
    if not info['arm64']:
        raise Refuse('不是 arm64 程序')
    if info['cryptid']:
        raise Refuse('受 FairPlay 加密（cryptid=1），不能安装')
    if info['sig'] is None:
        raise Refuse('程序没有代码签名（请先做临时签名，例如 ldid -S 或用 Xcode 构建）')
    blobs = code_directories(data, info['sig'][0])
    cd = next((c for c in blobs['cd'] if c['htype'] == HASH_SHA256), None)
    if cd is None:
        raise Refuse('代码签名里没有 SHA-256 的代码目录')
    if cd['page'] and cd['page'] != PAGE:
        raise Refuse(f"代码按 {cd['page']} 字节分页，本机要求 {PAGE}（请以 16K 页重新签名）")
    if verify:
        page = cd['page'] or (cd['code_limit'] or 1)
        base = off
        for i in range(cd['n_code']):
            chunk = data[base + i * page: base + min((i + 1) * page, cd['code_limit'])]
            want = data[cd['hashes'] + 32 * i: cd['hashes'] + 32 * i + 32]
            if hashlib.sha256(chunk).digest() != want:
                raise Refuse(f'第 {i} 页与签名不符（文件被改动或签名无效）')
    cdhash = hashlib.sha256(data[cd['start']:cd['start'] + cd['len']]).digest()[:CDHASH_LEN]
    ent = plistlib.loads(blobs['ent']) if blobs['ent'] else None
    return cdhash, ent


# ---------------------------------------------------------------------------
# 授权检查

def check_entitlements(ent, where):
    if not ent:
        return
    for key, value in ent.items():
        if key in FORBIDDEN_ENT_EXACT or any(key.startswith(p) for p in FORBIDDEN_ENT_PREFIX):
            raise Refuse(f'{where} 申请了受限的授权 "{key}"，超出普通应用的范围，拒绝安装')
        if key == 'platform-application' and value:
            raise Refuse(f'{where} 申请以平台程序身份运行，拒绝安装')


# ---------------------------------------------------------------------------
# .ipa / 应用包

def safe_members(zf):
    """返回 zip 里安全的成员名（挡住绝对路径和 .. 穿越）。"""
    out = []
    for name in zf.namelist():
        p = Path(name)
        if p.is_absolute() or '..' in p.parts:
            raise Refuse(f'压缩包里有不安全的路径：{name}')
        out.append(name)
    return out


def read_ipa(path):
    """读入 .ipa，返回 (应用目录名, {包内相对路径: bytes})。"""
    with zipfile.ZipFile(path) as zf:
        names = safe_members(zf)
        apps = sorted({n.split('/')[1] for n in names
                       if n.startswith('Payload/') and len(n.split('/')) >= 2 and n.split('/')[1].endswith('.app')})
        if len(apps) != 1:
            raise Refuse(f'.ipa 里应恰好有一个 Payload/*.app，实际 {apps or "没有"}')
        app = apps[0]
        files = {}
        for n in names:
            prefix = f'Payload/{app}/'
            if n.startswith(prefix) and not n.endswith('/'):
                files[n[len(prefix):]] = zf.read(n)
    return app, files


def app_metadata(files):
    info = files.get('Info.plist')
    if info is None:
        raise Refuse('应用里没有 Info.plist')
    plist = plistlib.loads(info)
    exe = plist.get('CFBundleExecutable')
    if not exe or exe not in files:
        raise Refuse(f'Info.plist 指定的主程序 {exe!r} 不在包里')
    return {
        'name': plist.get('CFBundleDisplayName') or plist.get('CFBundleName') or exe,
        'id': plist.get('CFBundleIdentifier', ''),
        'version': plist.get('CFBundleShortVersionString') or plist.get('CFBundleVersion') or '',
        'exec': exe,
        'minimum': plist.get('MinimumOSVersion', ''),
    }


def analyse(files):
    """检查整个包，返回 (元数据, 排序去重后的 CDHash 列表)。有问题抛 Refuse。"""
    meta = app_metadata(files)
    cdhashes, mach_count = [], 0
    for rel, data in sorted(files.items()):
        slices = macho_slices(data)
        if not slices:
            continue
        mach_count += 1
        where = '主程序' if rel == meta['exec'] else rel
        arm64 = [(o, s) for (o, s) in slices if parse_macho(data, o, s)['arm64']]
        if not arm64:
            raise Refuse(f'{where} 没有 arm64 分片')
        for off, size in arm64:
            if parse_macho(data, off, size)['cryptid']:
                raise Refuse(f'{where} 受 FairPlay 加密（cryptid=1），不能安装；只支持未加密的开源或自编译应用')
            cdhash, ent = cdhash_of(data, off, size)
            check_entitlements(ent, where)
            cdhashes.append(cdhash)
    if mach_count == 0:
        raise Refuse('包里没有可执行的 Mach-O')
    meta['mach_count'] = mach_count
    return meta, sorted(set(cdhashes))


# ---------------------------------------------------------------------------
# 信任列表模块与容器文件

def trust_module(cdhashes):
    """第 2 版信任列表模块，格式与 src/metal/trust.py 完全一致。
    交给 src/uefi/build.sh 的 --owner-trust-cache，在启动时作为工程模块装入内核信任列表。"""
    entries = b''.join(h + bytes([HASH_SHA256, 0, 0, 0]) for h in sorted(set(cdhashes)))
    return struct.pack('<I16sI', 2, hashlib.sha256(entries).digest()[:16], len(entries) // 24) + entries


# ---------------------------------------------------------------------------
# 命令

def inspect(path):
    size = Path(path).stat().st_size
    app, files = read_ipa(path)
    try:
        meta, cdhashes = analyse(files)
    except Refuse as why:
        print(f'应用：{app}')
        print(f'大小：{size} 字节')
        print(f'结论：不能安装 — {why}')
        return 1
    print(f'应用：{meta["name"]}  ({app})')
    print(f'标识：{meta["id"]}')
    print(f'版本：{meta["version"]}')
    print(f'大小：{size} 字节')
    print(f'可执行文件：{meta["mach_count"]} 个，CDHash {len(cdhashes)} 个')
    print('结论：可以安装（未加密，签名齐全）')
    return 0


def stage(path, outdir):
    out = Path(outdir)
    app, files = read_ipa(path)
    meta, cdhashes = analyse(files)
    appdir = out / 'payload' / app
    for rel, data in files.items():
        dst = appdir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
    (out / 'app.trustcache').write_bytes(trust_module(cdhashes))
    record = {'bundle': app, 'name': meta['name'], 'id': meta['id'], 'version': meta['version'],
              'exec': meta['exec'], 'cdhashes': [h.hex() for h in cdhashes]}
    (out / 'app.json').write_text(json.dumps(record, ensure_ascii=False, indent=2) + '\n')
    print(f'已准备 {meta["name"]}：{len(files)} 个文件，{len(cdhashes)} 个 CDHash')
    print(f'  {out / "payload" / app}  （应用包）')
    print(f'  {out / "app.trustcache"}  （信任列表模块，交给 src/uefi/build.sh 的 OUT_DIR/apps.trustcache）')
    return 0


# ---------------------------------------------------------------------------
# 自测：合成 Mach-O（不依赖 iPhone SDK）

def _build_macho(pages_data, *, arm64=True, cryptid=0, sign=True, htype=HASH_SHA256,
                 ident=b'selftest', ent=None, page=PAGE):
    """造一个最小的 64 位 Mach-O，可选临时签名，用于自测。

    布局：header(32) | load commands | text | signature。每页摘要覆盖签名之前的整段
    （[0, codeLimit)），codeLimit 等于签名的起始偏移，与真机的 Mach-O 一致。"""
    text = b''.join(pages_data)
    header_size = 32
    cmds_size = (24 if cryptid else 0) + (16 if sign else 0)
    total_cmds = (1 if cryptid else 0) + (1 if sign else 0)
    sig_off = header_size + cmds_size + len(text)     # 签名紧跟在 text 之后
    cmds = b''
    if cryptid:
        cmds += struct.pack('<6I', LC_ENCRYPTION_INFO_64, 24, 0, len(text), cryptid, 0)
    if sign:
        cmds += struct.pack('<4I', LC_CODE_SIGNATURE, 16, sig_off, 0)   # datasize 占位，解析不校验它
    cpu = CPU_ARM64 if arm64 else 0x0100000d
    header = struct.pack('<7Ii', MH_MAGIC_64, cpu, 0, 2, total_cmds, len(cmds), 0, 0)
    prefix = header + cmds + text
    assert len(prefix) == sig_off
    if not sign:
        return prefix
    code_limit = sig_off
    n_code = (code_limit + page - 1) // page
    hashes = b''.join(hashlib.sha256(prefix[i * page:min((i + 1) * page, code_limit)]).digest()
                      for i in range(n_code))
    ident_b = ident + b'\0'
    # CodeDirectory v0x20400：固定头 48 字节（到 scatterOffset），再接标识字符串和每页摘要
    cd_fixed = 48
    ident_off = cd_fixed
    hash_off = ident_off + len(ident_b)
    cd = struct.pack('>II', CSMAGIC_CODEDIRECTORY, 0)           # magic, length（先占位）
    cd += struct.pack('>II', 0x20400, 0x2)                     # version, flags（0x2 = 临时签名）
    cd += struct.pack('>I', hash_off)                          # hashOffset
    cd += struct.pack('>I', ident_off)                         # identOffset
    cd += struct.pack('>II', 0, n_code)                        # nSpecialSlots, nCodeSlots
    cd += struct.pack('>I', code_limit)                        # codeLimit
    cd += struct.pack('>BBBB', 32, htype, 0, page.bit_length() - 1)   # hashSize, hashType, platform, pageSize
    cd += struct.pack('>II', 0, 0)                            # spare2, scatterOffset
    assert len(cd) == cd_fixed
    cd = cd + ident_b + hashes
    cd = cd[:4] + struct.pack('>I', len(cd)) + cd[8:]          # 填上 length
    blobs = [(0, cd)]
    if ent is not None:
        xml = plistlib.dumps(ent)
        blobs.append((5, struct.pack('>2I', CSMAGIC_EMBEDDED_ENTITLEMENTS, 8 + len(xml)) + xml))
    index, payload, offset = b'', b'', 12 + 8 * len(blobs)
    for slot, blob in blobs:
        index += struct.pack('>2I', slot, offset)
        payload += blob
        offset += len(blob)
    sig = struct.pack('>3I', CSMAGIC_EMBEDDED_SIGNATURE, offset, len(blobs)) + index + payload
    return prefix + sig


def selftest():
    import io
    ok = True

    def check(name, cond):
        nonlocal ok
        print(('通过' if cond else '失败') + ' — ' + name)
        ok = ok and cond

    text = [bytes([i % 251]) * PAGE for i in range(3)]

    # 1) 临时签名的 arm64 程序：能算出 CDHash，且自验一致
    good = _build_macho(text)
    try:
        h, ent = cdhash_of(good, 0, len(good))
        check('临时签名程序算出 20 字节 CDHash', len(h) == CDHASH_LEN)
    except Refuse as e:
        check(f'临时签名程序不应被拒：{e}', False)

    # 2) cryptid=1 必须被拒
    enc = _build_macho(text, cryptid=1)
    try:
        cdhash_of(enc, 0, len(enc))
        check('cryptid=1 应被拒', False)
    except Refuse:
        check('cryptid=1 被拒', True)

    # 3) 未签名必须被拒
    uns = _build_macho(text, sign=False, cryptid=0)
    try:
        cdhash_of(uns, 0, len(uns))
        check('未签名应被拒', False)
    except Refuse:
        check('未签名被拒', True)

    # 4) 改动内容后页校验失败：翻转一个代码字节（text 紧随 load commands，在签名之前）
    tampered = bytearray(good)
    tampered[64] ^= 0xff
    try:
        cdhash_of(bytes(tampered), 0, len(tampered))
        check('被改动的程序应被拒（页校验）', False)
    except Refuse:
        check('被改动的程序被拒', True)

    # 5) 受限授权必须被拒
    priv = _build_macho(text, ent={'com.apple.private.foo': True})
    try:
        _, ent = cdhash_of(priv, 0, len(priv))
        check_entitlements(ent, '主程序')
        check('受限授权应被拒', False)
    except Refuse:
        check('受限授权被拒', True)

    # 6) 普通授权放行
    normal = _build_macho(text, ent={'application-identifier': 'TEAM.com.example.app',
                                      'get-task-allow': True})
    try:
        _, ent = cdhash_of(normal, 0, len(normal))
        check_entitlements(ent, '主程序')
        check('普通授权放行', True)
    except Refuse as e:
        check(f'普通授权不应被拒：{e}', False)

    # 7) 信任列表模块格式：版本 2，条数正确，按 CDHash 升序
    hashes = [bytes([3]) * 20, bytes([1]) * 20, bytes([2]) * 20]
    mod = trust_module(hashes)
    ver, _, cnt = struct.unpack_from('<I16sI', mod, 0)
    entries = mod[24:]
    order = [entries[i:i + 20] for i in range(0, len(entries), 24)]
    check('模块版本为 2', ver == 2)
    check('模块条数为 3', cnt == 3)
    check('模块按 CDHash 升序', order == sorted(order))

    # 8) 打包成最小 .ipa 并整体分析
    plist = {'CFBundleExecutable': 'App', 'CFBundleIdentifier': 'com.example.app',
             'CFBundleName': 'App', 'CFBundleShortVersionString': '1.0'}
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w') as zf:
        zf.writestr('Payload/App.app/Info.plist', plistlib.dumps(plist))
        zf.writestr('Payload/App.app/App', good)
        zf.writestr('Payload/App.app/Frameworks/Lib.dylib', _build_macho(text[:1]))
    buf.seek(0)
    tmp = Path(__file__).resolve().parent / '.ipa-selftest.ipa'
    tmp.write_bytes(buf.getvalue())
    try:
        app, files = read_ipa(tmp)
        meta, cds = analyse(files)
        check('合成 .ipa 可安装，含两个 CDHash', app == 'App.app' and len(cds) == 2)
    except Refuse as e:
        check(f'合成 .ipa 不应被拒：{e}', False)
    finally:
        tmp.unlink(missing_ok=True)

    # 10) 加密分片的 .ipa 被整体拒绝
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w') as zf:
        zf.writestr('Payload/App.app/Info.plist', plistlib.dumps(plist))
        zf.writestr('Payload/App.app/App', good)
        zf.writestr('Payload/App.app/Frameworks/Enc.dylib', _build_macho(text[:1], cryptid=1))
    buf.seek(0)
    tmp.write_bytes(buf.getvalue())
    try:
        _, files = read_ipa(tmp)
        analyse(files)
        check('含加密框架的 .ipa 应被拒', False)
    except Refuse:
        check('含加密框架的 .ipa 被拒', True)
    finally:
        tmp.unlink(missing_ok=True)

    print('全部通过' if ok else '有未通过的项')
    return 0 if ok else 1


def module(output, ipas):
    cdhashes = []
    for path in ipas:
        _, files = read_ipa(path)
        _, cds = analyse(files)
        cdhashes += cds
    Path(output).write_bytes(trust_module(sorted(set(cdhashes))))
    print(f'{len(set(cdhashes))} 个 CDHash 写入 {output}')
    return 0


def main(argv):
    if len(argv) >= 2 and argv[1] == 'inspect' and len(argv) == 3:
        return inspect(argv[2])
    if len(argv) >= 2 and argv[1] == 'stage' and len(argv) == 4:
        return stage(argv[2], argv[3])
    if len(argv) >= 4 and argv[1] == 'module':
        return module(argv[2], argv[3:])
    if len(argv) == 2 and argv[1] == 'selftest':
        return selftest()
    sys.exit(__doc__)


if __name__ == '__main__':
    try:
        sys.exit(main(sys.argv))
    except Refuse as why:
        print(f'不能安装：{why}', file=sys.stderr)
        sys.exit(2)
