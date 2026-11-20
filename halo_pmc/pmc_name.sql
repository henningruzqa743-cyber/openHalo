-- HaloPMC 计数器定义表
-- pmutype : perf_event_attr.type  0 HARDWARE, 1 SOFTWARE, 3 HW_CACHE, 4 RAW(Intel，其他 CPU 需改 pe_config)
-- pe_config: perf_event_attr.config
-- config1 : perf_event_attr.config1（0x0614 表示按 CPU 统计）
-- config2 : 1 = 只统计用户态（exclude_kernel / exclude_hv）
drop table if exists pmc_name;
create table pmc_name(pcm_name varchar(40), pmutype int, pe_config int, config1 int, config2 int);

insert into pmc_name values('cycles',         0, 0,   0, 1);
insert into pmc_name values('Instructions',         0, 1,   0, 1);
insert into pmc_name values('PERF_COUNT_HW_CACHE_L1D_RD',    3, 0,   0, 1);
insert into pmc_name values('PERF_COUNT_HW_CACHE_L1D_MISS_RD',  3, 65536,  0, 1);
insert into pmc_name values('MEM_INST_RETIRED_ALL_STORES',    4, 33488,  0, 1);
insert into pmc_name values('cpu_clk_unhalted_cycles',      4, 60,  0, 1);

delete from pmc_name where pcm_name like 'mem_load_retired%';

insert into pmc_name values('mem_load_retired_l1_miss',    4, 2257,  0, 1);
insert into pmc_name values('mem_load_retired_l2_miss',    4, 4305,  0, 1);
insert into pmc_name values('mem_load_retired_l3_miss',    4, 8401,  0, 1);

insert into pmc_name values('cycle_activity_stalls_mem_any',    4, 335549603,  0, 1);
insert into pmc_name values('cycle_activity_stalls_total',    4, 67110051,  0, 1);

insert into pmc_name values('cycle_activity_statlls_l1d_miss',    4, 201329827,  0, 1);
insert into pmc_name values('cycle_activity_statlls_l2d_miss',    4, 83887523,  0, 1);
insert into pmc_name values('cycle_activity_statlls_l3d_miss',    4, 100664995,  0, 1);

insert into pmc_name values('UOPS_EXECUTED_1_UOP_EXEC',    4, 16777649,  0, 1);
insert into pmc_name values('UOPS_EXECUTED_2_UOP_EXEC',    4, 33554865,  0, 1);
insert into pmc_name values('UOPS_EXECUTED_3_UOP_EXEC',    4, 50332081,  0, 1);
insert into pmc_name values('UOPS_EXECUTED_4_UOP_EXEC',    4, 67109297,  0, 1);

insert into pmc_name values('ICache_Reads',        4, 128,  0, 1);
insert into pmc_name values('ICACHE_16B_IFDATA_ACCESS',     4, 896,  0, 1);
insert into pmc_name values('ICACHE_64B_IFTAG_HIT',      4, 387,  0, 1);
insert into pmc_name values('ICACHE_64B_IFTAG_MISS',      4, 643,  0, 1);
insert into pmc_name values('ITLB_MISSES_WALK_COMPLETED',    4, 3717,  0, 1);
insert into pmc_name values('ITLB_MISSES_STLB_HIT',      4, 8325,  0, 1);

-- 软件事件：没有硬件 PMU 的环境（如 Apple 芯片上的 Linux 虚拟机）也能使用
insert into pmc_name values('cpu-clock',        1, 0, 0, 0);
insert into pmc_name values('task-clock',       1, 1, 0, 0);
insert into pmc_name values('page-faults',      1, 2, 0, 0);
insert into pmc_name values('context-switches', 1, 3, 0, 0);
