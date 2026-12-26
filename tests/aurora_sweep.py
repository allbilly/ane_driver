"""Compare Aurora's actual confinement code against its stock mapping policy."""
from pathlib import Path
import subprocess
import tempfile

source = (Path.home() / "aurora-patched/drivers/accel/ane/ane_drv.c").read_text()
start = source.index("VISIBLE_IF_KUNIT bool ane_bo_stays_mapped(")
end = source.index("\n}", source.index("static int ane_dart_confine(")) + 2
fixture = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint64_t u64;
struct ane_bo { u64 client_id, job_seq; bool mapped; };
struct ane_device { u64 job_seq, mapped_client; };
static struct ane_bo pool[4];
static bool skip_sweep;
static int fail = -1;
#define VISIBLE_IF_KUNIT static
#define EXPORT_SYMBOL_IF_KUNIT(x)
#define READ_ONCE(x) (x)
#define lockdep_assert_held(x) ((void)0)
#define list_for_each_entry_safe(b,t,l,n) \
    for (b=pool,t=pool+4;b!=t;++b) if (b->mapped)
static void ane_bo_dart_unmap(struct ane_device *d, struct ane_bo *b) {
    b->mapped=false;
}
static int ane_bo_dart_map(struct ane_device *d, struct ane_bo *b) {
    if (b-pool==fail) return -1;
    b->mapped=true;
    return 0;
}
"""
cases = r"""
int main(void) {
    struct ane_device d = {0};
    for (int i=0;i<4;i++) pool[i].client_id=1+i/2;
    for (int initial=0;initial<16;initial++)
    for (int first=1;first<16;first++)
    for (int second=1;second<16;second++)
    for (int client=1;client<=2;client++) {
        d.mapped_client=0;
        int expected=initial;
        for (int i=0;i<4;i++) pool[i].mapped=initial & (1<<i);
        for (int step=0;step<3;step++) {
            int who=step ? client : 1, mask=step ? second : first;
            int owned=who==1 ? 3 : 12;
            struct ane_bo *job[4];
            int n=0;
            for (int i=0;i<4;i++) if (mask & (1<<i)) job[n++]=pool+i;
            skip_sweep=step!=2;
            u64 seq=d.job_seq;
            bool hit=skip_sweep && d.mapped_client==who && !(mask & ~owned);
            assert(!ane_dart_confine(&d,who,job,n));
            assert((seq==d.job_seq)==hit);
            expected=(expected & owned)|mask;
            for (int i=0;i<4;i++) assert(pool[i].mapped==!!(expected & (1<<i)));
        }
    }
    struct ane_bo *job[]={pool,pool+1};
    skip_sweep=true;
    assert(!ane_dart_confine(&d,1,job,1));
    assert(d.mapped_client==1);
    fail=1;
    assert(ane_dart_confine(&d,1,job,2)==-1 && !d.mapped_client);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "sweep"
    subprocess.run(["cc", "-Wall", "-Werror", "-x", "c", "-", "-o", exe],
                   input=fixture + source[start:end] + cases, text=True, check=True)
    subprocess.run([exe], check=True)
print("Aurora sweep: 7200 mapping sequences and map failure PASS")
