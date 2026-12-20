"""Run the actual event drain against simulated MMIO, without a device."""
from pathlib import Path
import subprocess
import tempfile

src = Path('ane_tm.c').read_text()


def section(start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


test = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <sys/types.h>
typedef uint32_t u32;
typedef unsigned long long u64;
struct ane_request { u32 nid, td_count; };
struct ane_device {
    struct ane_timeline *timeline;
    pthread_mutex_t stats_lock;
    u64 busy_ns, busy_since, completed_jobs;
};
#define spin_lock pthread_mutex_lock
#define spin_unlock pthread_mutex_unlock
struct device { struct ane_device *data; };
struct device_attribute;
#define dev_get_drvdata(d) ((d)->data)
#define sysfs_emit(buf, ...) snprintf(buf, 4096, __VA_ARGS__)
#define BIT(n) (1U << (n))
static u64 ns;
static u64 ktime_get_ns(void) { return ++ns; }
static u32 ops[64], values[64], pos;
static u32 rd(u32 off) { assert(pos<64); ops[pos]=off; return values[pos++]; }
#define tm_read32(a,o) rd(o)
#define tm_write32(a,o,v) do { u32 tmp=(v); assert(tmp==2); ops[pos++]=0x100+(o); } while(0)
''' + section('#define TM_IRQ_EVTC', '#define tm_read32') + section(
    '#define TM_SLOTS', 'static int ane_timeline_show') + section(
    'static u64 ane_busy_ns', 'static DEVICE_ATTR_RO') + section(
    'static int ane_tm_collect_events', 'static int ane_tm_poll_step') + r'''
static struct ane_timeline t;
static struct ane_device dev = { .timeline=&t, .stats_lock=PTHREAD_MUTEX_INITIALIZER };
static struct ane_request req = {7,4};
static pthread_mutex_t engine = PTHREAD_MUTEX_INITIALIZER;
static void *writer(void *arg) {
    (void)arg;
    for (int i=0;i<10000;i++) {
        pthread_mutex_lock(&engine);
        tm_record(&dev,'E',0,i,i,0);
        pthread_mutex_unlock(&engine);
    }
    return NULL;
}
int main(void) {
    const u32 expected[] = {0x14,0x18,0x1c,0x20,0x24,0x28,0x2c,0x30,0x34,0x38,
                            0x6c,0x16c,0x54};
    values[0]=values[5]=values[12]=1;
    values[1]=values[6]=0x05070003;
    values[3]=0xffffffff; values[8]=0;
    for (int enabled=0;enabled<2;enabled++) {
        t.active=enabled ? &req : NULL;
        u32 done=0, counts[2]={0}, last[2]={0};
        pos=0;
        assert(!ane_tm_collect_events(&dev,NULL,&done,NULL,NULL));
        assert(!done && pos==12 && !memcmp(ops,expected,12*sizeof(u32)));
        pos=0;
        assert(ane_tm_collect_events(&dev,&req,&done,counts,last)==1);
        assert(done==3 && counts[0]==1 && counts[1]==1);
        assert(last[0]==values[1] && last[1]==values[6]);
        assert(pos==13 && !memcmp(ops,expected,sizeof(expected)));
        assert(t.head==4U*enabled);
    }
    assert(t.slots[0].kind=='S' && t.slots[1].kind=='S');
    assert(t.slots[2].kind=='E' && t.slots[2].tick==0xffffffff);
    assert(t.slots[3].line==1 && t.slots[3].tick==0);
    u32 done=0;
    pos=0; values[5]=4097;
    assert(ane_tm_collect_events(&dev,&req,&done,NULL,NULL)==-EIO);
    assert(pos==6 && done==1 && t.slots[5].kind=='X');
    pthread_t th;
    assert(!pthread_create(&th,NULL,writer,NULL));
    for (int i=0;i<10000;i++) {
        struct ane_timeline snapshot;
        pthread_mutex_lock(&engine);
        memcpy(&snapshot,&t,sizeof(t));
        pthread_mutex_unlock(&engine);
        for (u64 j=0;j<snapshot.head && j<TM_SLOTS;j++) {
            u64 n=snapshot.head-j;
            assert(snapshot.slots[(n-1)%TM_SLOTS].ns==n);
        }
    }
    assert(!pthread_join(th,NULL));
    assert(t.head==10006 && t.slots[(t.head-1)%TM_SLOTS].tick==9999);
    ns=100;
    ane_stats_update(&dev,true);
    struct device d={&dev};
    char buf[4096];
    ane_stats_show(&d,NULL,buf);
    assert(!strcmp(buf,"busy_ns 1\njobs 0\nin_flight 1\n"));
    assert(ane_busy_ns(&dev,110)==9 && !dev.completed_jobs);
    ns=120;
    ane_stats_update(&dev,false);
    assert(ane_busy_ns(&dev,200)==20 && dev.completed_jobs==1);
    ns=220;
    ane_stats_update(&dev,true);
    ns=240;
    ane_stats_update(&dev,false);
    assert(ane_busy_ns(&dev,300)==40 && dev.completed_jobs==2);
    ane_stats_show(&d,NULL,buf);
    assert(!strcmp(buf,"busy_ns 40\njobs 2\nin_flight 0\n"));
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp)/'timeline'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-pthread', '-x', 'c',
                    '-', '-o', exe], input=test, text=True, check=True)
    subprocess.run([exe], check=True)
print('TM drain, overflow and concurrent ring snapshots PASS')
