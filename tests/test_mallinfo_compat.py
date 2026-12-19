"""Regression test for the engine-only Android mallinfo rebinding.

Run with: python3 -m unittest discover -s tests
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MallinfoCompatTest(unittest.TestCase):
    def test_engine_import_is_rebound_without_changing_glibc(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "fixture.c").write_text(r'''
#include <stddef.h>
typedef struct { size_t v[10]; } AndroidInfo;
extern AndroidInfo mallinfo(void);
AndroidInfo fixture(void) { return mallinfo(); }
''')
            (tmp / "test.c").write_text(r'''
#include <assert.h>
#include <dlfcn.h>
#include <malloc.h>
#include <stddef.h>
typedef struct { size_t v[10]; } AndroidInfo;
int pbx_patch_engine_mallinfo(void *);
int main(int argc, char **argv) {
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(h && pbx_patch_engine_mallinfo(h));
    AndroidInfo (*query)(void) = dlsym(h, "fixture");
    assert(query);
    AndroidInfo result = query();
    assert(result.v[0] > 0 && result.v[0] == result.v[7]);
    for (int i = 1; i < 10; i++) if (i != 7) assert(result.v[i] == 0);
    /* Native glibc callers still receive the glibc ABI, not the 80-byte one. */
    struct mallinfo native = mallinfo();
    assert(native.arena >= 0);
    return 0;
}
''')
            cc = os.environ.get("CC", "cc")
            subprocess.run([cc, "-shared", "-fPIC", str(tmp / "fixture.c"),
                            "-o", str(tmp / "fixture.so")], check=True)
            subprocess.run([cc, "-Wno-deprecated-declarations", str(tmp / "test.c"),
                            str(ROOT / "runtime/loader/mallinfo_compat.c"), "-ldl",
                            "-o", str(tmp / "test")], check=True)
            subprocess.run([str(tmp / "test"), str(tmp / "fixture.so")], check=True)


if __name__ == "__main__":
    unittest.main()
