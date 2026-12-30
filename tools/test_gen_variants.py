"""Exercise gen.py's branch partition and emission with synthetic cheat variants."""
import os
import re
import struct
import sys
from collections import Counter
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

import gen


def generate(directory, cheats, *, words=None, boundaries=(0x1000, 0x1020), patches=None):
    m = gen.Module.__new__(gen.Module)
    m.base = m.lo = 0x1000
    m.words = words or [0xd65f03c0] * 16  # RET
    m.hi = m.lo + 4 * len(m.words)
    m.boundaries = lambda: boundaries
    m.mu = None
    m.resolved_tables = {}
    m.nso = SimpleNamespace(image=struct.pack(f'<{len(m.words)}I', *m.words).ljust(4096, b'\0'))
    m.lifter = gen.Lifter(m.base, 'c')
    m.stats, m.cache, m.patches = Counter(), {}, patches or {}
    path = directory / 'cheats.txt'
    path.write_text(cheats)
    args = ['gen.py', 'main', 'unused', '0x1000', str(directory), '--chunk', '1']
    with patch.object(gen, 'Module', return_value=m), patch.object(sys, 'argv', args), \
            patch.dict(os.environ, LARECOMP_CHEATS=str(path)), patch.dict(gen.VARIANTS, clear=True):
        gen.main()
    return ''.join(p.read_text() for p in sorted(directory.glob('main_[0-9]*.c')))


with TemporaryDirectory() as temp:
    root = Path(temp)
    stock = generate(root, '')
    assert re.findall(r'void (f_\w+)\(Cpu \*c\) \{', stock) == ['f_1000', 'f_1020']

    # 1020 -> 1028 starts local. Splitting at 1024 makes 1028 an external
    # target on the next scan. BL needs an entry even within one function.
    code = generate(root, """[Test]
04000000 00000000 14000009
04000000 00000004 54000140
04000000 00000008 54000060
04000000 0000000C 94000003
04000000 00000020 14000002
04000000 00000030 14000004
""")
    defined = re.findall(r'void (f_\w+)\(Cpu \*c\) \{', code)
    assert defined == ['f_1000', 'f_1018', 'f_1020', 'f_1024', 'f_1028', 'f_102c'], defined
    assert set(re.findall(r'\b(f_\w+)\(c\)', code)) <= set(defined)
    assert 'goto L_1014;' in code and 'L_1014:;' in code
    assert 'rt_dispatch(c);' in code and 'f_1040' not in code
    assert generate(root, '') == stock

    # A cheat branch at a hook must neither split the target function nor replace the hook.
    hooks = {0x1000: lambda m, a: 'keep_hook();', 0x1010: lambda m, a: 'other_hook();'}
    mixed = generate(root, """[Mixed]
04000000 00000000 14000009
04000000 00000004 D503201F
[Same hook]
04000000 00000000 12C00000
""", patches=hooks)
    assert 'keep_hook();' in mixed and 'f_1024(' not in mixed
    assert 'rw == 0xd503201full' in mixed
    assert (root / 'cheat_variants.txt').read_text().splitlines() == ['4 d503201f', 'hook 0', 'hook 10']

    # Two cheats patch the same site. Keep both targets and deduplicate identical words.
    multi = generate(root, """[Local]
04000000 00000000 14000003
[External]
04000000 00000000 14000009
04000000 00000000 14000009
""")
    assert multi.count('rw == 0x14000003ull') == multi.count('rw == 0x14000009ull') == 1
    assert 'goto L_100c;' in multi and 'L_100c:;' in multi
    assert 'return f_1024(c);' in multi and 'void f_1024(Cpu *c) {' in multi

    # A local jump across two C parts must enter the second part at the exact label.
    split = generate(root, '[Split]\n04000000 00000000 14000801\n',
                     words=[0xd65f03c0] * (0x4000 // 4), boundaries=(0x1000,))
    assert 'c->pc = 0x3004ull; __attribute__((musttail)) return f_1000_p1(c);' in split
    assert 'case 0x3004ull: goto L_3004;' in split and 'L_3004:;' in split
    assert 'f_3004(' not in split

    # CMP W0,#1; B.HI first case; ADR X1,0x1040; SUB X1,X1,#40; ADD X1,X1,X0,LSL #2; BR X1.
    # ADR points past text so it does not pre-partition the cases. A cheat
    # later separates the branch from both cases, only naming the first one.
    table = [0x7100041f, 0x540000a8, 0x100001c1, 0xd100a021, 0x8b000821, 0xd61f0020] + [0xd65f03c0] * 10
    local = generate(root, '', words=table)
    assert 'switch (c->x[1])' in local
    assert 'case 0x1018ull: goto L_1018;' in local and 'case 0x101cull: goto L_101c;' in local
    straddle = generate(root, '[Split cases]\n04000000 00000020 17FFFFFF\n', words=table)
    assert 'case 0x1018ull: goto L_1018;' in straddle and 'f_1018(' not in straddle
    assert 'case 0x101cull: __attribute__((musttail)) return f_101c(c);' in straddle
    separated = generate(root, '[Split table]\n04000000 00000020 17FFFFFE\n', words=table)
    assert 'void f_101c(Cpu *c) {' in separated  # the branch variant names only 1018
    for dest in ('1018', '101c'):
        assert f'void f_{dest}(Cpu *c) {{' in separated
        assert f'case 0x{dest}ull: __attribute__((musttail)) return f_{dest}(c);' in separated

    try:
        generate(root, '[Invalid]\n04000000 00000004 12C00000\n')
    except SystemExit as error:
        assert 'cheats.txt' in str(error) and '0x4' in str(error) and '12c00000' in str(error)
    else:
        raise AssertionError('unsupported variant accepted')

print('cheat branch entry checks passed')
