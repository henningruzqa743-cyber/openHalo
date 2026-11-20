/*-------------------------------------------------------------------------
 *
 * halo_pmc.h
 *	  HaloPMC: CPU PMC (Performance Monitor Counter) observability for openHalo.
 *
 * Basic mode (PmcOpen/PmcReadData/PmcPrint/PmcClose) switches counters on and
 * off with prctl().  Fast mode (PmcFastOpen/PmcFastBegin/PmcFastEnd) keeps the
 * counters running and reads them from user space (rdpmc on x86, mrs on
 * aarch64) through the perf mmap page, so a code segment inside a hot loop
 * can be measured without a syscall per iteration.
 *
 * src/include/utils/halo_pmc.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef HALO_PMC_H
#define HALO_PMC_H

#include <stdio.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <sys/wait.h>
#include "postgres.h"
#include "utils/hsearch.h"  // for HTAB

#include <sys/ioctl.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <sched.h>      // CPU 亲和性类函数
#include <unistd.h>     /* sysconf */

/* 参数：要打开的 CPU PMC 记数器 */
extern char *halo_pmc_list;

/*
 * 参数：观测方式
 *   0 关闭
 *   1 基础功能：整个循环前后用 prctl 打开、关闭计数器
 *   2 循环内用 prctl 只观测“代码段 2”（用来对比 prctl 的失真）
 *   3 循环内用低消耗读取只观测“代码段 2”
 */
extern int halo_pmc_mode;

#define HALO_PMC_OFF            0
#define HALO_PMC_WHOLE          1
#define HALO_PMC_LOOP_PRCTL     2
#define HALO_PMC_LOOP_FAST      3

static inline unsigned long rdtscp(void)
{
#if defined(__aarch64__)
    unsigned long tsc;
    asm volatile
    (
        "mrs %0, cntvct_el0":"=r"(tsc)
    );
    return tsc;
#else
    unsigned int    lo,
                    hi;
    __asm__ __volatile__
    (
        "rdtscp":"=a"(lo),"=d"(hi)::"rcx"
    );
    return (unsigned long)hi<<32|lo;
#endif
}

static inline unsigned long rdtsc(void)
{
#if defined(__aarch64__)
    unsigned long tsc;
    asm volatile
    (
        "mrs %0, cntvct_el0":"=r"(tsc)
    );
    return tsc;
#else
    unsigned int    lo,
                    hi;
    __asm__ __volatile__
    (
        "rdtsc":"=a"(lo),"=d"(hi)
    );
    return (unsigned long)hi<<32|lo;
#endif
}

struct read_format
{
    uint64 nr;
    uint64 time_enabled;    // PMC 一共打开了多长时间
    uint64 time_running;    // 有多长时间是此 PMC 的活动时间
    struct
    {
        uint64 value;
        uint64 id;
    } values[];
};

#define PMC_DATA_SIZE 40
#define PMC_NUM 10          // CPU 中最多有 10 个记录结果的寄存器

extern MemoryContext TopMemoryContext;

struct pmc_data
{
    int fd;
    uint64 id;
    char name[40];
    uint32 pmutype;      // PMU Type, PERF_TYPE_HARDWARE, ...
    uint64 pe_config;    // PMU config, PERF_COUNT_HW_INSTRUCTIONS or umask & event, ...
    uint64 config1;
    uint64 config2;
    int pid;
    int num;
    unsigned long value;
    unsigned long time_enabled;
    unsigned long time_running;
    double scale;
    double scale_value;
    HTAB *pmcHashTab;

    /* 低消耗读取（fast mode）使用 */
    struct perf_event_mmap_page *mpage; // perf mmap 页，内含硬件计数器编号等
    uint64 begin;        // 代码段开始时的计数值
    uint64 delta;        // 代码段累计增量
    uint64 samples;      // 代码段被执行的次数
    double overhead;     // 一次 Begin/End 本身产生的计数（校准值）
};

typedef struct PMCHashItem
{
    char pmcName[40];
    uint64 pmuType;
    uint64 peConfig;
    uint64 config1;
    uint64 config2;
} PMCHashItem;

extern struct pmc_data _PmcData[PMC_NUM];

extern void SetPmcData(struct pmc_data *pmc, char *name, uint32 pmutype, uint64 pe_config, uint64  config1, uint64 config2, int pid);
extern void PmcOpenInternal(struct pmc_data *pmc);
extern void PmcClose(struct pmc_data *pmc);
extern void PmcInit(void);
extern int PmcOpen(void);
extern int SetFirstPmc(struct pmc_data *pmc);
extern void PmcReadData(uint32 cumulation);
extern void PmcPrint(void);

extern int PmcFastOpen(void);
extern void PmcFastPrint(void);
extern void PmcFastClose(void);

static inline long
perf_event_open(struct perf_event_attr *hw_event, pid_t pid,
                int cpu, int group_fd, unsigned long flags)
{
    int ret;

    ret = syscall(__NR_perf_event_open, hw_event, pid, cpu,
                    group_fd, flags);
    return ret;
}

static inline void
PmcEnable(void)
{
    prctl(PR_TASK_PERF_EVENTS_ENABLE);
    return;
}

static inline void
PmcDisable(void)
{
    prctl(PR_TASK_PERF_EVENTS_DISABLE);
    return;
}

static inline void
PmcReset(void)
{
    int                 i,
                        num;
    struct pmc_data     *pmc;

    prctl(PR_TASK_PERF_EVENTS_DISABLE);

    pmc = _PmcData;
    num = pmc[0].num;
    for(i = 0; i < num; i++)
    {
        ioctl(pmc[i].fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    }
}

/* ---------------------------------------------------------------------
 * 低消耗读取
 * ---------------------------------------------------------------------
 */

/* 直接读硬件计数器，idx 是 mmap 页中的 index - 1 */
static inline uint64
PmcRdpmc(uint32 idx)
{
#if defined(__aarch64__)
    uint64 val;

    /* 31 号是周期计数器 PMCCNTR，其余经 PMSELR 选择后读 PMXEVCNTR */
    if (idx == 31)
    {
        asm volatile("mrs %0, pmccntr_el0" : "=r"(val));
    }
    else
    {
        asm volatile("msr pmselr_el0, %0" : : "r"((uint64) idx));
        asm volatile("isb");
        asm volatile("mrs %0, pmxevcntr_el0" : "=r"(val));
    }
    return val;
#else
    uint32 lo,
           hi;

    asm volatile("rdpmc" : "=a"(lo), "=d"(hi) : "c"(idx));
    return (uint64) hi << 32 | lo;
#endif
}

/*
 * 读一个计数器的当前值，算法见 linux/perf_event.h 中
 * struct perf_event_mmap_page 的注释。不能在用户态读时退回到 read() 系统调用。
 */
static inline uint64
PmcReadCounter(struct pmc_data *pmc)
{
    struct perf_event_mmap_page *pc = pmc->mpage;
    uint32  seq,
            idx,
            width;
    uint64  count,
            val;
    int64   pmcval;

    if (pc != NULL)
    {
        do
        {
            seq = pc->lock;
            __asm__ __volatile__("" ::: "memory");
            idx = pc->index;
            count = pc->offset;
            if (!(pc->cap_user_rdpmc && idx))
                goto slow;
            width = pc->pmc_width;
            pmcval = PmcRdpmc(idx - 1);
            pmcval <<= 64 - width;
            pmcval >>= 64 - width;      // 按计数器位宽做符号扩展
            count += pmcval;
            __asm__ __volatile__("" ::: "memory");
        } while (pc->lock != seq);

        return count;
    }

slow:
    if (read(pmc->fd, &val, sizeof(val)) != sizeof(val))
        return 0;
    return val;
}

/* 代码段开始：记录所有计数器的当前值 */
static inline void
PmcFastBegin(void)
{
    int     i,
            num = _PmcData[0].num;

    for (i = 0; i < num; i++)
        _PmcData[i].begin = PmcReadCounter(&_PmcData[i]);
}

/* 代码段结束：累加增量 */
static inline void
PmcFastEnd(void)
{
    int     i,
            num = _PmcData[0].num;
    uint64  now[PMC_NUM];

    /* 先全部读完再计算，减少计算本身对计数器的干扰 */
    for (i = 0; i < num; i++)
        now[i] = PmcReadCounter(&_PmcData[i]);

    for (i = 0; i < num; i++)
    {
        _PmcData[i].delta += now[i] - _PmcData[i].begin;
        _PmcData[i].samples++;
    }
}

#endif							/* HALO_PMC_H */
/* HALO CODES END */
