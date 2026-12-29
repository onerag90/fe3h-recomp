"""The one-shot decoder must stay off when any part of its call sequence changes."""
from types import SimpleNamespace

from patches import BLOCK_READER, FE3H_MAIN_BUILD_ID, fe3h_patches


def selected(words, build=FE3H_MAIN_BUILD_ID, name="main"):
    module = SimpleNamespace(name=name, nso=SimpleNamespace(build_id=build),
                             in_text=words.__contains__, word=words.__getitem__)
    return 0x70009e482c in fe3h_patches(module)


assert selected(BLOCK_READER)
assert not selected(BLOCK_READER, build="unknown")
assert not selected(BLOCK_READER, name="sdk")
for address in BLOCK_READER:
    changed = BLOCK_READER.copy()
    changed[address] ^= 1
    assert not selected(changed)
    del changed[address]
    assert not selected(changed)
print("resource reader site checks passed")
