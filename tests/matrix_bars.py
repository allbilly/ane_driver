"""Exercise the patched drivers' actual enqueue code without loading a module."""
from pathlib import Path
import subprocess
import tempfile


PRELUDE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define ktime_get_ns() 0ULL
#define DRM_ANE_TILE_COUNT 32
#define ANE_TILE_COUNT 32
#define ANE_TQ_BAR_ALL 0
#define ANE_TQ_BAR_UNUSED 1
#define ANE_TQ_BAR_AUDIT 2
#define ANE_TQ_BAR_REUSE 3
#define READ_ONCE(x) (x)
#define lockdep_assert_held(x) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
#define TQ_STATUS(q) 32
#define TQ_BAR1(q, i) (i)
#define TQ_SIZE1(q) 33
#define TQ_ADDR1(q) 34
#define TQ_NID1(q) 35
static u32 regs[36];
static int writes;
#define tq_read32(a, r) regs[r]
#define tq_write32(a, r, v) do { regs[r] = (v); writes++; } while (0)
struct ane_request { int qid; u32 bar[32], td_size, btsp_iova, nid; bool profile_submit; u64 enqueue_ns; };
#ifdef OMARCHY
static unsigned int tq_bar_cache = 3;
struct ane_tq_bar {
    bool t8103, valid;
    u32 val[32];
    int qid, skipped, verified, verified_nonzero, mismatch, written;
};
struct ane_device { struct ane_tq_bar tq_bar; };
#define VALID d.tq_bar.valid
#define TARGET d.tq_bar.t8103
#define DISABLE() (tq_bar_cache = 0)
#else
static bool reuse_bars = true;
struct ane_device { bool bars_valid, bars_t8103; int bars_qid; u32 bars[32]; };
#define VALID d.bars_valid
#define TARGET d.bars_t8103
#define DISABLE() (reuse_bars = false)
#endif
"""

TRIAL = r"""
static struct ane_device d;
static struct ane_request req = {.qid=4, .td_size=504, .bar={0x4000}};
static void check(int n) {
    writes = 0;
    assert(ane_tm_enqueue(&d, &req) == 0);
    assert(writes == n + 4);
    for (int i=0; i<32; ++i) assert(regs[i] == req.bar[i]);
#ifdef LOCAL
    /* ane_submit() clears the shadow on error after enqueue returns. */
    VALID = false;
#else
    assert(!VALID);
#endif
}
int main(void) {
    TARGET = true;
    check(32);
    VALID = true; check(0);
    VALID = true; req.bar[31] = 0x8000; check(1);
    VALID = true; req.bar[31] = 0; req.bar[0] += 0x4000; check(2);
    VALID = true; req.qid++; check(32);
    /* No successful completion: lost registers must be rewritten. */
    regs[0] = 0; check(32);
#ifndef LOCAL
    VALID = true; TARGET = false; check(32);
#endif
    VALID = true; TARGET = true; DISABLE(); check(32);
}
"""


def main():
    for name, source in [
        ("local", Path(__file__).resolve().parents[1] / "ane_tm.c"),
        ("omarchy", "omarchy-ane-patched/ane/src/ane_tm.c"),
        ("aurora", "aurora-patched/drivers/accel/ane/ane_tm.c"),
    ]:
        text = (Path.home() / source).read_text()
        start = text.index("int ane_tm_enqueue(")
        enqueue = text[start:text.index("\n}", start) + 2]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-D" + name.upper(),
                            "-x", "c", "-", "-o", exe], check=True, text=True,
                           input=PRELUDE + enqueue + TRIAL)
            subprocess.run([exe], check=True)
        print(name, "BAR enqueue: PASS")


if __name__ == "__main__":
    main()
