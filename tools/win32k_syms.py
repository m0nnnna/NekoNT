#!/usr/bin/env python3
"""Find the win32k.sys functions and data that ntlayer calls directly, by name, in LiberNT's .symz symbol table
(sdk/include/reactos/symz.h), and write their addresses with the file's checksum.

usage: win32k_syms.py <win32k.sys> <out>"""
import hashlib, lzma, os, struct, sys

NAMES = ('SynchronizeDriver', 'UserEnterShared', 'UserEnterExclusive', 'UserLeave', 'ProcessTimers', 'co_IntGraphicsCheck', 'MasterTimer')
# written when the file has them; ntlayer starts without
OPTIONAL = ('NrGuiAppsRunning', 'ghMouseDevice', 'ghKeyboardDevice', 'gdwPendingSystemThreads', 'ptiRawInput', 'UserGetCurrentSession')


class SymsError(Exception):
    pass


def _section(data, name):
    pe = struct.unpack_from('<I', data, 0x3c)[0]
    if data[:2] != b'MZ' or data[pe:pe + 4] != b'PE\0\0':
        raise SymsError('not a PE image')
    count = struct.unpack_from('<H', data, pe + 6)[0]
    table = pe + 24 + struct.unpack_from('<H', data, pe + 20)[0]
    for i in range(count):
        n, vsize, _, rsize, roff = struct.unpack_from('<8sIIII', data, table + i * 40)
        if n.rstrip(b'\0') == name:
            return data[roff:roff + min(vsize, rsize)]
    raise SymsError(f'no {name.decode()} section')


def _entries(block, rva):
    i = 0
    while i < len(block):
        delta = shift = 0
        while True:
            byte = block[i]
            i += 1
            delta |= (byte & 127) << shift
            shift += 7
            if byte < 128:
                break
        end = block.index(0, i)
        rva += delta
        yield rva, block[i:end].decode('latin-1')
        i = end + 1


def _parse(data):
    t = _section(data, b'.symz')
    magic, version, header_size, symbol_blocks, _, _, symbol_count = struct.unpack_from('<IHH4I', t, 0)
    if magic != 0x5A4D5953 or version != 2:
        raise SymsError(f'unsupported .symz table (magic {magic:#x}, version {version})')
    props, dict_size = struct.unpack_from('<BI', t, 36)
    filters = [{'id': lzma.FILTER_LZMA1, 'lc': props % 9, 'lp': props // 9 % 5, 'pb': props // 45,
                'dict_size': max(dict_size, 4096)}]
    symbols = []
    for b in range(symbol_blocks):
        first, offset, packed, unpacked = struct.unpack_from('<IIII', t, header_size + 16 * b)
        if offset + packed > len(t):
            raise SymsError('.symz block lies outside the table')
        block = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=filters).decompress(
            t[offset:offset + packed], max_length=unpacked)
        if len(block) != unpacked:
            raise SymsError('.symz block is truncated')
        symbols.extend(_entries(block, first))
    if len(symbols) != symbol_count:
        raise SymsError(f'.symz holds {len(symbols)} symbols, its header says {symbol_count}')
    return sorted(symbols)


def _read(pe_path):
    with open(pe_path, 'rb') as f:
        data = f.read()
    try:
        return data, _parse(data)
    except (struct.error, lzma.LZMAError, ValueError, IndexError) as e:
        raise SymsError(f'{pe_path}: malformed symbol table: {e}') from e
    except SymsError as e:
        raise SymsError(f'{pe_path}: {e}') from e


def read_symbols(pe_path):
    return _read(pe_path)[1]


def write_syms(pe_path, out_path):
    data, symbols = _read(pe_path)
    lines = ['sha256 ' + hashlib.sha256(data).hexdigest()]
    for name in NAMES + OPTIONAL:
        found = [rva for rva, n in symbols if n == name]
        if name in OPTIONAL and not found:
            continue
        if len(found) != 1 or not found[0]:
            raise SymsError(f'{pe_path}: expected one address for {name}, found {len(found)}')
        lines.append(f'{name} {found[0]:#x}')
    with open(out_path + '.part', 'w') as f:
        f.write('\n'.join(lines) + '\n')
    os.replace(out_path + '.part', out_path)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    try:
        write_syms(sys.argv[1], sys.argv[2])
    except (SymsError, OSError) as e:
        sys.exit(f'win32k_syms: {e}')
