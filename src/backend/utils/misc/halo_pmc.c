/*-------------------------------------------------------------------------
 *
 * halo_pmc.c
 *	  HaloPMC: CPU PMC observability for openHalo.
 *
 * 使用方法：
 *   1. 创建 public.pmc_name 表并插入计数器定义（见 halo_pmc/创建PMC表.sql）
 *   2. set halo_pmc_list = 'instructions,cycles,...';
 *   3. set halo_pmc_mode = 1|2|3;   (见 halo_pmc.h)
 *   4. 执行带 Hash Join 的 SQL，观测结果以 INFO 输出
 *
 * src/backend/utils/misc/halo_pmc.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "utils/hsearch.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/varlena.h"
#include "executor/spi.h"
#include "commands/explain.h"
#include "utils/halo_pmc.h"
#include "access/xact.h"

char *halo_pmc_list = NULL;
int halo_pmc_mode = HALO_PMC_WHOLE;

#define PMC_CALIBRATE_LOOPS 1000

struct pmc_data __attribute__((section("HALO_PMC"))) _PmcData[PMC_NUM];

void
SetPmcData(struct pmc_data *pmc, char *name, uint32 pmutype, uint64 pe_config, uint64 config1, uint64 config2, int pid)
{
    struct pmc_data         *pd;

    pd = pmc + pmc->num;
    strncpy(pd->name, name, 40);
    pd->name[39] = '\0';
    pd->pmutype = pmutype;
    pd->pe_config = pe_config;
    pd->config1 = config1;
    pd->config2 = config2;
    pd->pid = pid;
    pd->num = pmc->num;
    pd->fd = -1;
    pd->mpage = NULL;
    pd->value = 0;
    pd->delta = 0;
    pd->samples = 0;
    pmc->num++;
}

void
PmcOpenInternal(struct pmc_data *pmc)
{
    int         i = 0,
                num = pmc[0].num;

    for (i = 0; i < num; i++)
    {
        pmc[i].fd = SetFirstPmc(pmc + i);
        ioctl(pmc[i].fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    }

    // prctl(PR_TASK_PERF_EVENTS_DISABLE); /// 暂时关闭，可不设置
    prctl(PR_TASK_PERF_EVENTS_ENABLE);
    return;
}

void
PmcClose(struct pmc_data *pmc)
{
    int k, num;
    prctl(PR_TASK_PERF_EVENTS_DISABLE);

    num = pmc[0].num;

    for (k = 0; k < num; k++)
    {
        if (pmc[k].fd >= 0)
            close(pmc[k].fd);
        pmc[k].fd = -1;
    }
    return ;
}

/*
 * 初始化：把 public.pmc_name 表读入 HASH 表。只需执行一次，PmcOpen 时若
 * 尚未初始化会自动调用。
 *
 * 既可在事务外调用（自己开启、提交事务），也可在查询执行过程中调用（复用
 * 当前事务）。
 */
void
PmcInit(void)
{
    uint32              i;
    HTAB                *hTable;
    HASHCTL		        hctl;
    PMCHashItem         *pmcHashItem;
    Datum               tPmcName;
    MemoryContext       cxt,
                        old_cxt;
    struct pmc_data     *pmc = _PmcData;
    bool                ownXact = !IsTransactionState();
    bool                isNull;
    const char  *chk = "SELECT to_regclass('public.pmc_name') IS NOT NULL";
    const char  *sql = "SELECT lower(pcm_name), pmutype, pe_config, config1, config2 FROM public.pmc_name";

    hTable = pmc->pmcHashTab;
    if (hTable != NULL)
    {
        hash_destroy(hTable);
        pmc->pmcHashTab = NULL;
    }

    cxt = AllocSetContextCreate(TopMemoryContext, "Halo PMC hash memctx", ALLOCSET_DEFAULT_SIZES);

    old_cxt = MemoryContextSwitchTo(cxt);

	hctl.keysize = 40;
	hctl.entrysize = sizeof(PMCHashItem);
    hctl.hcxt = cxt;

    hTable = hash_create("Halo PMC Hash", 1024, &hctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

    if (ownXact)
    {
        StartTransactionCommand();
        PushActiveSnapshot(GetTransactionSnapshot());
    }

 	if (SPI_connect() != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed");

    /* pmc_name 表不存在时只给出提示，不影响正常 SQL */
    if (SPI_exec(chk, 0) != SPI_OK_SELECT ||
        !DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &isNull)))
    {
        elog(INFO, "Halo PMC: table public.pmc_name does not exist.");
    }
    else
    {
        if (SPI_exec(sql, 0) != SPI_OK_SELECT)
        {
            elog(ERROR, "SPI_exec failed: %s", sql);
        }

        for (i = 0; i < SPI_processed; i++)
        {
            char                *hKey_pmcName;
            TupleDesc           tupdesc = SPI_tuptable->tupdesc;
            HeapTuple           tuple = SPI_tuptable->vals[i];
            bool                found;

            // 获取 pmc_name，它将被做为 hash key
            tPmcName = (Datum)SPI_getvalue(tuple, tupdesc, 1);
            if (tPmcName == (Datum) 0)
                continue;

            hKey_pmcName = (char *)palloc0(40);
            strncpy(hKey_pmcName, (char *)tPmcName, 40);
            hKey_pmcName[39] = '\0';

            pmcHashItem = (PMCHashItem *)hash_search(hTable, (void *)hKey_pmcName, HASH_ENTER, &found);

            pmcHashItem->pmuType = DatumGetInt32(SPI_getbinval(tuple, tupdesc, 2, &isNull));
            pmcHashItem->peConfig = DatumGetInt32(SPI_getbinval(tuple, tupdesc, 3, &isNull));
            pmcHashItem->config1 = DatumGetInt32(SPI_getbinval(tuple, tupdesc, 4, &isNull));
            pmcHashItem->config2 = DatumGetInt32(SPI_getbinval(tuple, tupdesc, 5, &isNull));
        }
    }

    pmc->pmcHashTab = hTable;

	SPI_finish();

    if (ownXact)
    {
        PopActiveSnapshot();
        CommitTransactionCommand();
    }
    MemoryContextSwitchTo(old_cxt);
}

/*
 * 按 halo_pmc_list 在 HASH 表中查找计数器定义，填入 _PmcData。
 * 返回找到的计数器个数。
 */
static int
PmcLoadList(void)
{
    int                 i,
                        pid,
                        strLen;
    char                *rawStr;
    bool                found;
    List                *elemlist;
    ListCell            *l;
    PMCHashItem         *pmcHashItem;
    HTAB                *hTable;

    /* 上一次因 ERROR 中断而未关闭的计数器 */
    for (i = 0; i < _PmcData[0].num; i++)
    {
        if (_PmcData[i].mpage != NULL)
            munmap(_PmcData[i].mpage, sysconf(_SC_PAGESIZE));
        _PmcData[i].mpage = NULL;
    }
    PmcClose(_PmcData);
    _PmcData[0].num = 0;

    if (halo_pmc_list == NULL || halo_pmc_list[0] == '\0')
        return 0;

    if (_PmcData[0].pmcHashTab == NULL)
        PmcInit();
    hTable = _PmcData[0].pmcHashTab;

    /* Get PMC list */
    rawStr = pstrdup(halo_pmc_list);

    /* 转为小写字母 */
    strLen = strlen(rawStr);

    for (i = 0; i < strLen; i++)
    {
        rawStr[i] = pg_ascii_tolower(rawStr[i]);
    }

    /* Parse string into list of PMC */
    if (!SplitGUCList(rawStr, ',', &elemlist))
    {
        // syntax error in list
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                    errmsg("invalid list syntax in parameter \"%s\"",
                        "halo_pmc_list")));
    }

    pid = 0;

    foreach(l, elemlist)
    {
        char    hashKey[40]={0};
        char    *pmcName = (char *) lfirst(l);

        if (_PmcData[0].num >= PMC_NUM)
        {
            elog(INFO, "Halo PMC: at most %d counters, ignore %s.", PMC_NUM, pmcName);
            continue;
        }

        strncpy(hashKey, pmcName, 40);
        hashKey[39] = '\0';

        pmcHashItem = (PMCHashItem *) hash_search(hTable, hashKey, HASH_FIND, &found);
        if (!found)
        {
            elog(INFO, "Not found %s in HASH.", pmcName);
            continue;
        }

        SetPmcData(_PmcData, pmcName, pmcHashItem->pmuType, pmcHashItem->peConfig, pmcHashItem->config1, pmcHashItem->config2, pid);
    }

    list_free(elemlist);
    pfree(rawStr);

    return _PmcData[0].num;
}

// PMC 的入口函数
int
PmcOpen(void)
{
    if (PmcLoadList() == 0)
        return 0;

    PmcOpenInternal(_PmcData);

    return _PmcData[0].num;
}

int
SetFirstPmc(struct pmc_data *pmc)
{
    struct perf_event_attr              pe;     // Linux 系统结构，linux/perf_event.h

    memset(&pe, 0, sizeof(struct perf_event_attr));
    pe.size = sizeof(struct perf_event_attr);
    pe.type = pmc->pmutype;
    pe.config = pmc->pe_config;
    pe.disabled = 1;
    pe.exclude_kernel = pmc->config2;
    pe.exclude_hv = pmc->config2;
    pe.inherit = 0;                     // diting 中为 1
    pe.config1 = pmc->config1;
    pe.config2 = 0;
    pe.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED|PERF_FORMAT_TOTAL_TIME_RUNNING|PERF_FORMAT_GROUP;
    pe.sample_type = 0;

    if ( pmc->config1 != 0x0614)
        pmc->fd = perf_event_open(&pe, pmc->pid, -1, -1, 0);
    else
        pmc->fd = perf_event_open(&pe, -1, pmc->pid, -1, 0);

    /*
        pmc->config1 == 0x6014 时，需要为 perf_event_open 指定 CPU 号，才能精确的统计内存控制器中 Memory 方面的数据
        pmc->pid 中不是进程号，而是 CPU 号。
    */

    if (pmc->fd == -1)
    {
        elog(INFO, "First PMU open error. %s, %lu: %m", pmc->name, (uint64)pe.config);
        return -1;
    }
    ioctl( pmc->fd, PERF_EVENT_IOC_ID, &(pmc->id) );

    return pmc->fd;
}

void
PmcReadData(uint32 cumulation)
{

    int                 num,
                        k;
    char                buf[PMC_DATA_SIZE];
    struct read_format* rf;
    struct pmc_data     *pmc;

    prctl(PR_TASK_PERF_EVENTS_DISABLE);

    pmc = _PmcData;
    rf = (struct read_format*)buf;

    // 得到打开的 PMC 数量
    num = pmc[0].num;

    for (k = 0; k < num; k++)
    {
        memset(buf, 0, sizeof(buf));
        if (pmc[k].fd < 0 ||
            read(pmc[k].fd, rf, sizeof(struct read_format) + 0x10) <= 0 ||
            rf->time_enabled == 0)
        {
            /* 计数器没打开或从未运行 */
            rf->time_enabled = rf->time_running = 1;
            rf->values[0].value = 0;
        }

        if ( !cumulation )
        {
            pmc[k].value = rf->values[0].value;
            pmc[k].time_enabled = rf->time_enabled;
            pmc[k].time_running = rf->time_running;
            pmc[k].scale = (double) rf->time_running / rf->time_enabled;
            pmc[k].scale_value = pmc[k].scale > 0 ? (double)rf->values[0].value / pmc[k].scale : 0;
        }
        else
        {
            double  t = (double) rf->time_running / rf->time_enabled;
            pmc[k].value += rf->values[0].value;
            pmc[k].time_enabled += rf->time_enabled;
            pmc[k].time_running += rf->time_running;
            pmc[k].scale += t;
            pmc[k].scale_value += t > 0 ? (double)rf->values[0].value / t : 0;
        }
    }
    return ;
}

void
PmcPrint(void)
{
    int                 i,
                        num,
                        cur_cpu;
    struct pmc_data     *pmc = _PmcData;
    char                str[200];

    num = pmc[0].num;
    cur_cpu = sched_getcpu();
    snprintf(str, 10, "CPU:%d", cur_cpu);
    elog(INFO, "%s", str);

    for(i = 0; i < num; i++)
    {
		snprintf(str, 150, "%30s : %8.2f (%.2f) %8ld",
                                    pmc[i].name,
                                    pmc[i].scale_value,
                                    pmc[i].scale * 100,
                                    pmc[i].value);
        elog(INFO, "%s", str);
    }
}

/* ---------------------------------------------------------------------
 * 低消耗读取（大作业 1.2）
 *
 * prctl 每次调用都要进出内核，并让内核遍历本线程所有计数器，开销达数千条
 * 指令，放在循环里会把被测代码段的结果完全淹没。
 *
 * 这里的做法是：计数器打开后一直运行，不再开关；把 perf fd mmap 出来，
 * 内核在 mmap 页中给出该事件当前所在的硬件计数器编号(index)与基准值
 * (offset)。代码段前后各在用户态读一次硬件计数器（x86: rdpmc；aarch64:
 * mrs pmevcntr），差值累加即为代码段本身的计数，全程没有系统调用。
 * ---------------------------------------------------------------------
 */
int
PmcFastOpen(void)
{
    int                 i,
                        num;
    long                pagesize = sysconf(_SC_PAGESIZE);
    struct pmc_data     *pmc = _PmcData;

    num = PmcLoadList();

    for (i = 0; i < num; i++)
    {
        struct perf_event_attr  pe;
        void                   *addr;

        memset(&pe, 0, sizeof(pe));
        pe.size = sizeof(pe);
        pe.type = pmc[i].pmutype;
        pe.config = pmc[i].pe_config;
        pe.config1 = pmc[i].config1;
#if defined(__aarch64__)
        pe.config1 |= 0x2;          /* arm64 需显式申请用户态访问（还需 sysctl kernel.perf_user_access=1） */
#endif
        pe.disabled = 0;            /* 打开后一直运行 */
        pe.exclude_kernel = pmc[i].config2;
        pe.exclude_hv = pmc[i].config2;
        pe.read_format = 0;         /* read() 回退时只返回一个 u64 */

        pmc[i].fd = perf_event_open(&pe, 0, -1, -1, 0);
        if (pmc[i].fd == -1)
        {
            elog(INFO, "Fast PMU open error. %s, %lu: %m", pmc[i].name, (uint64) pe.config);
            continue;
        }

        addr = mmap(NULL, pagesize, PROT_READ, MAP_SHARED, pmc[i].fd, 0);
        pmc[i].mpage = (addr == MAP_FAILED) ? NULL : (struct perf_event_mmap_page *) addr;
    }

    /* 若之前有人用 prctl 关闭过本线程的计数器，这里统一打开 */
    prctl(PR_TASK_PERF_EVENTS_ENABLE);

    /*
     * 校准：空跑 Begin/End，得到读计数器本身的固定开销，输出时扣除。
     * 用户态读取没有系统调用，这个开销是稳定的，可以准确扣掉；prctl 的
     * 开销则会污染 cache、流水线，无法这样校准。
     */
    for (i = 0; i < PMC_CALIBRATE_LOOPS; i++)
    {
        PmcFastBegin();
        PmcFastEnd();
    }
    for (i = 0; i < num; i++)
    {
        /* 每次的固定开销是整数，取整以免偶发事件（如一次缺页）被摊到每次调用上 */
        pmc[i].overhead = rint((double) pmc[i].delta / PMC_CALIBRATE_LOOPS);
        pmc[i].delta = 0;
        pmc[i].samples = 0;
    }

    return num;
}

void
PmcFastPrint(void)
{
    int                 i,
                        num = _PmcData[0].num;
    struct pmc_data     *pmc = _PmcData;
    char                str[200];

    snprintf(str, sizeof(str), "CPU:%d (fast read)", sched_getcpu());
    elog(INFO, "%s", str);

    for (i = 0; i < num; i++)
    {
        bool    user = pmc[i].mpage != NULL && pmc[i].mpage->cap_user_rdpmc && pmc[i].mpage->index;

        double  net = (double) pmc[i].delta - pmc[i].overhead * pmc[i].samples;

        snprintf(str, sizeof(str), "%30s : %14.0f  avg %10.2f  (raw %lu, overhead %.2f/call) n=%lu  [%s]",
                 pmc[i].name,
                 net,
                 pmc[i].samples ? net / pmc[i].samples : 0,
                 pmc[i].delta,
                 pmc[i].overhead,
                 pmc[i].samples,
                 pmc[i].fd < 0 ? "not opened" : (user ? "user rdpmc" : "read() fallback"));
        elog(INFO, "%s", str);
    }
}

void
PmcFastClose(void)
{
    int     i,
            num = _PmcData[0].num;
    long    pagesize = sysconf(_SC_PAGESIZE);

    for (i = 0; i < num; i++)
    {
        if (_PmcData[i].mpage != NULL)
            munmap(_PmcData[i].mpage, pagesize);
        _PmcData[i].mpage = NULL;
    }
    PmcClose(_PmcData);
}
