"""Compile the local confinement loop against a small simulated mapping set."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
text = (ROOT / "ane_drv.c").read_text()
start = text.index("static int ane_dart_confine(")
confine = text[start:text.index("\n}", start) + 2]

fixture = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define ANE_CMD_GRAN 16
#include "ane_submit.h"
struct ane_bo { u64 client_id, job_seq; bool mapped; };
struct ane_device { u64 job_seq, mapped_client; };
struct iommu_iotlb_gather { int unused; };
static struct ane_bo pool[4];
static bool retain_client, dirty;
static int fail = -1;
#define lockdep_assert_held(x) ((void)0)
#define READ_ONCE(x) (x)
#define mutex_lock(x) ((void)0)
#define mutex_unlock(x) ((void)0)
#define iommu_iotlb_gather_init(x) ((void)0)
#define iommu_iotlb_sync(domain, gather) (dirty_global_sync())
#define list_for_each_entry_safe(bo,tmp,list,node) \
    for (bo=pool, tmp=pool+4; bo!=tmp; ++bo) if (bo->mapped)
static void dirty_global_sync(void) { assert(dirty); dirty=false; }
static bool ane_bo_dart_unmap_locked(struct ane_device *d, struct ane_bo *b,
                                     struct iommu_iotlb_gather *g) {
    b->mapped=false;
    dirty=true;
    return true;
}
static int ane_bo_dart_map_locked(struct ane_device *d, struct ane_bo *b) {
    assert(!dirty);
    if (b-pool == fail) return -ENOMEM;
    b->mapped=true;
    return 0;
}
"""
cases = r"""
static struct ane_device dev;
static void job(int client, int mask, int expected) {
    struct ane_bo *buffers[4];
    int n=0;
    for (int i=0;i<4;i++) if (mask & (1<<i)) buffers[n++]=pool+i;
    int ret=ane_dart_confine(&dev,buffers,n,client);
    assert(ret==(fail<0 ? 0 : -ENOMEM));
    assert(!dirty);
    for (int i=0;i<4;i++) assert(pool[i].mapped==!!(expected&(1<<i)));
}
int main(void) {
    pool[0].client_id=pool[1].client_id=1;
    pool[2].client_id=pool[3].client_id=2;
    job(1,1,1); job(1,2,2);
    retain_client=true;
    job(1,1,1); job(1,2,3);
    job(2,4,4); job(2,8,12);
    job(1,5,5); assert(!dev.mapped_client);
    job(1,2,2);
    fail=3; job(2,12,4); assert(!dev.mapped_client);
    fail=-1; job(2,8,8);
    job(2,4,12); retain_client=false; job(2,4,4);
    return 0;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "confine"
    subprocess.run(["cc", "-I", ROOT, "-std=c11", "-Wall", "-Werror", "-x", "c", "-", "-o", exe],
                   input=fixture + confine + cases, text=True, check=True)
    subprocess.run([exe], check=True)
print("DART client transitions, mixed ownership, partial map failure and sync: PASS")
