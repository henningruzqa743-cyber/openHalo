# HaloPMC：为 openHalo 增加 CPU PMC 可观测体系

对 Hash Join 建 HASH 表的过程（`MultiExecPrivateHash`）做 profiling，并实现在循环中只观测某个代码段的低消耗计数器读取。

## 改动的文件

| 文件 | 内容 |
|---|---|
| `src/include/utils/halo_pmc.h` | 数据结构、prctl 开关、用户态读计数器（`PmcRdpmc` / `PmcReadCounter` / `PmcFastBegin` / `PmcFastEnd`） |
| `src/backend/utils/misc/halo_pmc.c` | 初始化（读 `pmc_name` 表到 HASH）、打开/读取/输出/关闭计数器、低消耗模式的打开与校准 |
| `src/backend/utils/misc/Makefile` | 加入 `halo_pmc.o` |
| `src/backend/utils/misc/guc.c` | 新参数 `halo_pmc_list`、`halo_pmc_mode` |
| `src/backend/executor/nodeHash.c` | `MultiExecPrivateHash` 中埋点 |
| `halo_pmc/` | 计数器定义表、测试 SQL、独立对比程序 |

## 编译

```bash
./configure --enable-debug --enable-cassert --enable-depend --prefix=$HOME/prebuild/halo CFLAGS=-O0
make -j4 && make install
```

`--enable-depend` 很重要：修改 `halo_pmc.h` 里的结构体后，没有它 `nodeHash.o` 不会重新编译，结构体大小前后不一致，会导致 backend 崩溃。

## 使用

```sql
\i halo_pmc/pmc_name.sql          -- 初始化：创建计数器定义表 public.pmc_name

set halo_pmc_list = 'instructions,cycles,PERF_COUNT_HW_CACHE_L1D_RD,PERF_COUNT_HW_CACHE_L1D_MISS_RD';
set halo_pmc_mode = 1;            -- 见下表
select count(*) from t_probe p join t_build b on p.id = b.id;   -- 结果以 INFO 输出
```

完整示例见 [test.sql](test.sql)。

| `halo_pmc_mode` | 观测方式 |
|---|---|
| 0 | 关闭 |
| 1 | 基础功能：整个循环前后用 prctl 打开、关闭计数器（课件中的方式，默认） |
| 2 | 循环内每次用 prctl 打开、关闭，只观测“代码段 2”（计算 hash 值并插入）——用来展示 prctl 的失真 |
| 3 | 循环内用户态低消耗读取，只观测“代码段 2” |

`halo_pmc_list` 为空时不做任何观测。第一次使用时自动调用 `PmcInit()` 把 `pmc_name` 表读入 HASH 表；表不存在只给出提示，不影响 SQL。

## 扩展功能：低消耗读取计数器

### 问题

```c
for (;;)
{
    代码段 1;
    prctl(PR_TASK_PERF_EVENTS_ENABLE);
    代码段 2;
    prctl(PR_TASK_PERF_EVENTS_DISABLE);
    代码段 3;
}
```

每次 prctl 都要进出内核，并让内核遍历本线程的所有计数器。它本身的指令、cache/TLB 污染、流水线清空，都会混进“代码段 2”的计数里，而且大小不固定，无法扣除。

### 做法

1. `PmcFastOpen()`：计数器打开后一直运行，不再开关；把每个 perf fd `mmap` 出一页 `perf_event_mmap_page`
2. 内核在这一页里给出事件当前所在的硬件计数器编号 `index`、基准值 `offset`、位宽 `pmc_width`
3. `PmcFastBegin()` / `PmcFastEnd()` 在代码段前后**直接在用户态读硬件计数器**（x86：`rdpmc`；aarch64：`mrs pmxevcntr_el0` / `pmccntr_el0`），差值累加。全程没有系统调用
4. 读取过程用 `lock` 序号做无锁重试，防止读的过程中事件被调度到别的计数器
5. **校准**：打开后先空跑 1000 次 Begin/End，得到读计数器本身的固定开销，输出时扣除
6. 用户态读不可用时（软件事件，或 `cap_user_rdpmc = 0`）自动退回 `read()`，输出中会标注 `[user rdpmc]` 或 `[read() fallback]`

前提：

- x86：`/sys/bus/event_source/devices/cpu/rdpmc` 为 1（默认）
- aarch64：Linux ≥ 5.17，`sudo sysctl kernel.perf_user_access=1`
- `kernel.perf_event_paranoid` ≤ 2

### 对比结果

[pmc_bench.c](pmc_bench.c) 用课上的 `bd202609.c` 循环体作为“代码段 2”，循环 20 万次（QEMU 模拟的 ARM PMU，`-icount` 模式）：

| 方式 | instructions |
|---|---|
| A 整个循环只开关一次（参照） | 1,025,041 |
| B 循环内 prctl 开关 | 7,225,038 |
| C 循环内用户态读取 | 12,425,064 |
| D 空代码段，用户态读取（校准） | 12,000,060 |
| **C − D** | **425,004（每轮 2.1 条，与代码段 2 实际指令数相符）** |

B 比整个循环的数字还大 7 倍，并且 prctl 的内核部分被 `exclude_kernel` 排除了，看不见的 cache/流水线污染还没算进去。C 的读取开销是固定的，扣除后得到准确值。

注：QEMU 在 `-icount` 模式下 cycles 等于 instructions，也不模拟 cache，所以 cycles 和 cache 类计数器的失真程度要在物理机上测。

## 测试环境说明

- 开发机为 Apple M1，Lima 虚拟机（Ubuntu 24.04 aarch64）里没有硬件 PMU，只能用软件事件（`task-clock` 等）验证 openHalo 内的完整流程
- 2026-11-26 在 x86_64（Intel i7-12700H，WSL2 Ubuntu 24.04）上重走一遍：`--enable-depend` 编译安装通过，`test.sql` 的三种模式全部跑通（软件事件 task-clock 有值，mode 2 因循环内 prctl 膨胀到 mode 1 的 4.3 倍）；但 WSL2 不暴露 PMU，5 个硬件计数器全部 `No such file or directory`，mode 3 退回 `[read() fallback]`（校准开销 908 ns/次）
- 用户态读计数器的路径在 QEMU TCG（`-cpu max,pmu=on`）中验证
- 硬件计数器的真实数据需在 x86 / ARM 物理 Linux 机器上运行
