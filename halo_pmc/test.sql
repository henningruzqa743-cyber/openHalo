-- HaloPMC 测试：对 Hash Join 中建 HASH 表的过程（MultiExecPrivateHash）做 profiling
-- 用法：psql -f pmc_name.sql && psql -f test.sql

drop table if exists t_build, t_probe;
create table t_build(id int, v text);
create table t_probe(id int, v text);
insert into t_build select i, md5(i::text) from generate_series(1, 200000) i;
insert into t_probe select i, md5(i::text) from generate_series(1, 200000) i;
analyze t_build, t_probe;

-- 只走非并行的 Hash Join
set max_parallel_workers_per_gather = 0;
set enable_mergejoin = off;
set enable_nestloop = off;

explain (costs off) select count(*) from t_probe p join t_build b on p.id = b.id;

\echo ==== mode 1: 整个循环前后打开、关闭计数器
set halo_pmc_mode = 1;
set halo_pmc_list = 'task-clock,page-faults,context-switches,Instructions,cycles';
select count(*) from t_probe p join t_build b on p.id = b.id;

\echo ==== mode 2: 循环内用 prctl 只观测代码段 2
set halo_pmc_mode = 2;
select count(*) from t_probe p join t_build b on p.id = b.id;

\echo ==== mode 3: 循环内低消耗读取只观测代码段 2
set halo_pmc_mode = 3;
select count(*) from t_probe p join t_build b on p.id = b.id;

\echo ==== 关闭
set halo_pmc_list = '';
select count(*) from t_probe p join t_build b on p.id = b.id;
