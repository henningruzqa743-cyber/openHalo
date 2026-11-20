/*
 * pmc_bench.c
 *	  对比在循环中只观测“代码段 2”时，prctl 开关计数器与用户态低消耗读取
 *	  两种方式的结果失真程度。被测代码取自课上的 bd202609.c。
 *
 *	  读计数器的算法与 src/include/utils/halo_pmc.h 中 PmcReadCounter 相同。
 *
 * 编译：gcc -O2 -o pmc_bench pmc_bench.c
 * 运行：./pmc_bench [循环次数]
 *	  arm64 需先 sysctl kernel.perf_user_access=1
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>

#define NEV 2

static const char *ev_name[NEV] = {"instructions", "cycles"};
static const uint64_t ev_config[NEV] = {PERF_COUNT_HW_INSTRUCTIONS, PERF_COUNT_HW_CPU_CYCLES};

static int fd[NEV];
static struct perf_event_mmap_page *mp[NEV];

static inline uint64_t
rdpmc(uint32_t idx)
{
#if defined(__aarch64__)
	uint64_t	val;

	if (idx == 31)
		asm volatile("mrs %0, pmccntr_el0" : "=r"(val));
	else
	{
		asm volatile("msr pmselr_el0, %0" : : "r"((uint64_t) idx));
		asm volatile("isb");
		asm volatile("mrs %0, pmxevcntr_el0" : "=r"(val));
	}
	return val;
#else
	uint32_t	lo,
				hi;

	asm volatile("rdpmc" : "=a"(lo), "=d"(hi) : "c"(idx));
	return (uint64_t) hi << 32 | lo;
#endif
}

static inline uint64_t
read_counter(int k)
{
	struct perf_event_mmap_page *pc = mp[k];
	uint32_t	seq,
				idx,
				width;
	uint64_t	count;
	int64_t		pmc;

	do
	{
		seq = pc->lock;
		asm volatile("" ::: "memory");
		idx = pc->index;
		count = pc->offset;
		if (pc->cap_user_rdpmc && idx)
		{
			width = pc->pmc_width;
			pmc = rdpmc(idx - 1);
			pmc <<= 64 - width;
			pmc >>= 64 - width;
			count += pmc;
		}
		asm volatile("" ::: "memory");
	} while (pc->lock != seq);

	return count;
}

static int
open_counters(void)
{
	int			k;

	for (k = 0; k < NEV; k++)
	{
		struct perf_event_attr pe;

		memset(&pe, 0, sizeof(pe));
		pe.size = sizeof(pe);
		pe.type = PERF_TYPE_HARDWARE;
		pe.config = ev_config[k];
		pe.exclude_kernel = 1;
		pe.exclude_hv = 1;
#if defined(__aarch64__)
		pe.config1 = 0x2;		/* 申请用户态访问 */
#endif
		fd[k] = syscall(__NR_perf_event_open, &pe, 0, -1, -1, 0);
		if (fd[k] < 0)
		{
			perror(ev_name[k]);
			return -1;
		}
		mp[k] = mmap(NULL, sysconf(_SC_PAGESIZE), PROT_READ, MAP_SHARED, fd[k], 0);
		if (mp[k] == MAP_FAILED)
		{
			perror("mmap");
			return -1;
		}
	}
	return 0;
}

/* 用 read() 取计数值（计数器被 prctl 关闭时也能读） */
static uint64_t
read_syscall(int k)
{
	uint64_t	v = 0;

	if (read(fd[k], &v, sizeof(v)) != sizeof(v))
		perror("read");
	return v;
}

static volatile unsigned long sink;

/* 代码段 2：bd202609.c 中的循环体 */
#define SEG2(i) \
	do { \
		if (((i) & 0xf) == 0) \
		{ \
			k1 += (i); \
			k2++; \
		} \
	} while (0)

int
main(int argc, char **argv)
{
	unsigned long n = argc > 1 ? strtoul(argv[1], NULL, 10) : 1000000;
	unsigned long i,
				k1,
				k2;
	uint64_t	b[NEV],
				e[NEV],
				acc[NEV];
	int			k;

	if (open_counters() < 0)
		return 1;

	for (k = 0; k < NEV; k++)
		printf("%-12s cap_user_rdpmc=%d index=%u width=%u\n", ev_name[k],
			   (int) mp[k]->cap_user_rdpmc, mp[k]->index, mp[k]->pmc_width);
	printf("loop n = %lu\n\n", n);
	printf("%-36s %16s %16s\n", "", ev_name[0], ev_name[1]);

	/* A. 基准：整个循环只开关一次 */
	k1 = k2 = 0;
	prctl(PR_TASK_PERF_EVENTS_DISABLE);
	for (k = 0; k < NEV; k++)
		b[k] = read_syscall(k);
	prctl(PR_TASK_PERF_EVENTS_ENABLE);
	for (i = 0; i <= n; i++)
		SEG2(i);
	prctl(PR_TASK_PERF_EVENTS_DISABLE);
	for (k = 0; k < NEV; k++)
		e[k] = read_syscall(k);
	sink = k1 + k2;
	printf("%-36s %16lu %16lu\n", "A whole loop (reference)",
		   e[0] - b[0], e[1] - b[1]);

	/* B. 循环内用 prctl 只开代码段 2 */
	k1 = k2 = 0;
	for (k = 0; k < NEV; k++)
		b[k] = read_syscall(k);
	for (i = 0; i <= n; i++)
	{
		prctl(PR_TASK_PERF_EVENTS_ENABLE);
		SEG2(i);
		prctl(PR_TASK_PERF_EVENTS_DISABLE);
	}
	for (k = 0; k < NEV; k++)
		e[k] = read_syscall(k);
	sink = k1 + k2;
	printf("%-36s %16lu %16lu\n", "B segment 2, prctl on/off",
		   e[0] - b[0], e[1] - b[1]);

	/* C. 循环内用户态读取，只累加代码段 2 */
	prctl(PR_TASK_PERF_EVENTS_ENABLE);
	k1 = k2 = 0;
	memset(acc, 0, sizeof(acc));
	for (i = 0; i <= n; i++)
	{
		for (k = 0; k < NEV; k++)
			b[k] = read_counter(k);
		SEG2(i);
		for (k = 0; k < NEV; k++)
			e[k] = read_counter(k);
		for (k = 0; k < NEV; k++)
			acc[k] += e[k] - b[k];
	}
	sink = k1 + k2;
	printf("%-36s %16lu %16lu\n", "C segment 2, user-space read",
		   acc[0], acc[1]);

	/* D. 空代码段，得到 C 中读计数器本身的固定开销 */
	memset(acc, 0, sizeof(acc));
	for (i = 0; i <= n; i++)
	{
		for (k = 0; k < NEV; k++)
			b[k] = read_counter(k);
		for (k = 0; k < NEV; k++)
			e[k] = read_counter(k);
		for (k = 0; k < NEV; k++)
			acc[k] += e[k] - b[k];
	}
	printf("%-36s %16lu %16lu\n", "D empty segment, user-space read",
		   acc[0], acc[1]);

	return 0;
}
