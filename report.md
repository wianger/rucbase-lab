# Rucbase 实验报告

<div style="text-align:center">
    王艺杭<br>
    2023202316
</div>

## 前言

本系列实验以 Rucbase 为实验平台，按照“**存储管理（Lab1）→ 索引管理（Lab2）→ 查询执行（Lab3）→ 并发控制（Lab4）**”的递进路径，逐步实现数据库系统的核心组件。前置实验为 Lab4 提供了必要的底层能力：Lab1 提供页式存储与缓冲池，Lab2 提供 B+ 树索引与索引并发控制，Lab3 提供火山模型（Volcano Model）的查询执行框架与 DDL/DML/DQL 的基本支持；Lab4 在此之上实现 Strict 2PL 与 no-wait 死锁预防，并通过 next-key（记录锁 + 间隙锁）与插入意向锁解决幻读问题，最终达到可串行化隔离级别。

---

## Lab1 存储管理实验报告

### 摘要

Lab1 面向页式存储系统实现磁盘管理器、缓冲池与记录管理器，目标是在受限内存条件下以较低 I/O 开销支撑上层模块访问数据页。本实验实现了 `DiskManager` 的页面读写与文件/目录操作，`LRUReplacer` 的 LRU 淘汰策略，以及支持并发访问的 `BufferPoolManager`。在记录层实现 `RmFileHandle` 的插入/删除/更新与 `RmScan` 迭代扫描接口。通过提供的单元测试验证了页面一致性、淘汰正确性以及并发场景下的稳定性。

### 1. 实验目标与任务划分

依据实验文档，本实验需要完成：

- **磁盘存储管理（DiskManager）**：按 `(fd, page_no)` 定位页面偏移并进行读写；页号分配；文件/目录创建、删除、打开与关闭。
- **缓冲池替换策略（LRUReplacer）**：维护可淘汰帧集合，支持 `victim/pin/unpin`。
- **缓冲池管理器（BufferPoolManager）**：实现 `new_page/fetch_page/unpin_page/delete_page/flush_page/flush_all_pages`，并保证并发正确性。
- **记录管理器（RmFileHandle/RmScan）**：基于页内 bitmap 的堆文件组织，实现记录操作与遍历。

### 2. 系统设计与关键数据结构

#### 2.1 页与页标识

系统以固定大小页面（`PAGE_SIZE`）为 I/O 与缓存单位，`PageId{fd,page_no}` 唯一标识磁盘页，缓冲池中的 `Page` 维护：

- `id_`：当前 frame 承载的 `PageId`
- `data_`：页数据
- `pin_count_`：引用计数（>0 表示不可淘汰）
- `is_dirty_`：脏页标志（需要回写）

#### 2.2 记录页组织

记录文件采用堆文件组织：每页由页头（含 `num_records/next_free_page_no`）与 bitmap + slots 组成。bitmap 标记 slot 是否占用，以支持 O(1) 查询空闲槽位以及顺序遍历。

### 3. 关键实现

#### 3.1 DiskManager：页面读写与文件系统操作

- **页面读写**：使用 `pread/pwrite` 按 `page_no * PAGE_SIZE` 定位偏移，要求返回字节数与 `num_bytes` 一致，否则抛出内部错误。
- **页号分配**：对每个打开文件维护自增计数，`allocate_page` 返回并递增。
- **文件/目录**：文件层使用 `open/close/unlink` 等系统调用；目录层使用更稳健的 `std::filesystem`（创建/删除目录）避免 `system("mkdir/rm -r")` 的安全与可控性问题。

#### 3.2 LRUReplacer：LRU 淘汰策略

采用“**双结构**”实现：`list<frame_id_t>` 维护时间顺序（队首最近、队尾最久未使用），`unordered_map<frame_id_t, iterator>` 维护 O(1) 定位。并发安全通过 `std::mutex` 保护每次操作的原子性。

#### 3.3 BufferPoolManager：并发缓冲池管理

本实现遵循如下关键不变式：

- **映射一致性**：若 `page_table` 中存在 `pid -> fid`，则 `pages_[fid].id_ == pid`。
- **淘汰安全**：仅 `pin_count==0` 的页面可进入 replacer 并被淘汰。
- **回写语义**：淘汰/删除脏页前必须回写；显式 `flush_page` 无条件将页内容写盘。

为提升并发性能、避免全局互斥，本实验采用**分片页表（Sharded Page Table）**：

- `page_table_shards_[s]`：每片一个独立 `unordered_map`，由 `shard_latches_[s]` 保护，避免对同一容器的并发 `insert/erase` 引发未定义行为。
- `free_latch_`：串行化 victim 选择路径，并与 `pin_count==0 ↔ 1` 的竞争进行协调，防止“刚被重新 pin 的页面仍被误淘汰”。
- `replacer_` 内部自带锁，`pin/unpin/victim` 为线程安全操作。

典型流程（以 `fetch_page` 为例）：

1. **快速命中**：在 shard 锁下找到映射，若 `pin_count>0` 则直接 `++pin_count` 返回（不经过全局同步）。
2. **慢路径**：若 miss 或命中但 `pin_count==0`，则在 `free_latch_` 下二次检查并选择 victim；先删除旧映射再释放 `free_latch_`，随后完成回写与读入，最后发布新映射并置 `pin_count=1`。

此外，`unpin_page` 采用 `is_dirty_ |= is_dirty` 保留脏信息，避免将已修改页面错误覆盖为非脏页。

#### 3.4 记录管理器：RmFileHandle 与 RmScan

- **插入**：从 `first_free_page_no` 获取空闲页或创建新页；bitmap 找到空闲 slot，复制 record；若页满则更新空闲链表。
- **删除**：bitmap 清零并递减 `num_records`；若页面从满变为非满，更新空闲链表。
- **更新**：覆盖写 slot 并置脏。
- **遍历**：`RmScan` 使用 bitmap 的 `next_bit(true, ...)` 定位下一个有效记录，实现线性扫描。

### 4. 正确性分析与复杂度

- **时间复杂度**：在缓冲池命中时 `fetch_page/unpin_page` 为 O(1)；LRU 淘汰为 O(1)；记录插入/删除在页内 bitmap 搜索为 O(#slots/word)（实现中为位图扫描）。
- **正确性**：通过 pin_count/replacer 的协同保证淘汰不破坏在用页；通过脏页回写保证持久性；通过分片页表避免并发数据结构损坏，保证并发测试稳定通过。

### 5. 实验与结果

按照实验文档提供的测试点进行验证：

- `disk_manager_test`：页面读写与文件操作正确。
- `lru_replacer_test`：LRU 行为与边界条件正确。
- `buffer_pool_manager_test`：包含并发压力测试，验证无崩溃、无数据错乱。
- `record_manager_test`：记录插入/删除/更新与扫描结果正确。

### 6. 小结

Lab1 完成了 DBMS 存储子系统的最小闭环：磁盘页 I/O、缓冲池缓存与记录组织，为后续索引与查询执行提供了统一的底层抽象与性能基础。

---

## Lab2 索引管理实验报告

### 摘要

Lab2 实现 B+ 树索引管理器，支持查找、插入、删除以及索引并发控制。索引采用唯一键语义，叶结点以链表连接以支持范围扫描。并发控制采用基于页级 latch 的蟹行协议（crabbing protocol）：查找使用共享 latch，自顶向下锁耦合并逐层释放；插入/删除使用排他 latch，并在“安全结点”处释放祖先 latch，从而在保证正确性的同时提高并发度。

### 1. 实验目标

- **B+ 树查找**：结点内二分查找（`lower_bound/upper_bound`），以及整树查找（`find_leaf_page/get_value`）。
- **B+ 树插入**：叶子插入、结点分裂、向父结点递归插入、必要时创建新根。
- **B+ 树删除**：叶子删除、结点合并/重分配、根结点调整。
- **索引并发控制**：支持多线程并发查找/插入/删除，避免结构破坏与死锁。

### 2. 数据结构设计

- **索引文件头（IxFileHdr）**：记录根页、首/尾叶、页面数量、键长与阶数等。
- **结点页头**：记录 `is_leaf/parent/num_key/prev_leaf/next_leaf` 等元数据。
- **内部结点表示**：使用 `Rid{page_no}` 作为子指针；为满足“键值对数量一致”的工程约束，内部结点第 0 个 key 存储子树最小 key。
- **叶结点链表**：`prev_leaf/next_leaf` 形成有序链，用于范围扫描。

### 3. 核心算法实现

#### 3.1 查找与范围扫描

- **结点内查找**：利用 `ix_compare` + 二分查找实现 `lower_bound/upper_bound`。
- **整树查找**：自根向下定位叶结点，在叶内 `leaf_lookup` 获取 `Rid`。
- **范围扫描（IxScan）**：以 `(leaf,page_slot)` 的 `Iid` 作为游标，遍历叶链表。实现中对当前叶页执行 pin + 读 latch，并在跨叶时采用 latch coupling 先锁住 next leaf 再释放当前页，保证并发安全。

#### 3.2 插入

插入流程为：定位叶 → 插入保持有序 → 若溢出则 split → 将新结点信息插入父结点 → 递归向上直到根稳定。叶结点 split 还需维护叶链表指针，内部结点 split 需更新孩子 parent 指针。

#### 3.3 删除

删除流程为：定位叶 → 删除键 → 若欠满则 coalesce/redistribute → 必要时 adjust_root。合并与重分配需同步维护父结点分隔键与叶链表结构。

#### 3.4 索引并发控制（蟹行协议）

实现策略：

- **读操作（FIND）**：沿路径加共享 latch，进入子结点后释放父结点 latch（只保留当前结点 latch）。
- **写操作（INSERT/DELETE）**：对根结点加全局 `root_latch_` 防止根变化竞争；沿路径加排他 latch；当子结点满足“安全结点”条件时释放祖先 latch（crabbing），减少锁持有范围；事务维护 `index_latch_page_set_` 用于统一释放。

安全结点判定遵循实验文档定义：插入时 `size+1<max_size` 为安全；删除时 `size-1>=min_size` 为安全（根结点特殊处理）。

### 4. 正确性与复杂度分析

- **查找复杂度**：\(O(\log_f N)\)，其中 \(f\) 为扇出。
- **插入/删除复杂度**：均摊 \(O(\log_f N)\)，分裂/合并每层为 \(O(f)\)。
- **正确性**：通过 latch-coupling 与 root_latch_ 保证结构修改的互斥与可见性；通过叶链表维护保证范围扫描的有序性与终止性。

### 5. 实验与结果

按照文档给出的测试：

- `b_plus_tree_insert_test`：覆盖插入与扫描一致性（含 1~10000 规模）。
- `b_plus_tree_delete_test`：覆盖删除、合并/重分配、根调整等边界情况。
- `b_plus_tree_concurrent_test`：50 线程并发插入/查找/删除（10000 规模）验证并发正确性与稳定性。

### 6. 小结

Lab2 在 Lab1 存储抽象之上实现了可用于查询优化与加速的 B+ 树索引，并引入页级并发控制，为 Lab3 的 index scan 与 Lab4 的 next-key 锁提供关键基础。

---

## Lab3 查询执行实验报告

### 摘要

Lab3 以火山模型为核心实现 SQL 查询执行框架，完成 DDL（库/表/索引管理）、DML（插入/删除/更新）与基础 DQL（选择、投影、连接、排序）算子。系统从解析与计划生成得到算子树，执行阶段通过 `AbstractExecutor` 的迭代接口（`beginTuple/nextTuple/Next/is_end`）逐条产生结果，并按要求将输出写入文件。实验还实现了索引扫描算子与索引维护，使查询在可用索引条件下获得更稳定的输出与更高性能。

### 1. 实验目标

- 实现元数据管理与 DDL：`open_db/close_db/create_table/drop_table/create_index/drop_index`。
- 实现查询执行算子：顺序扫描、索引扫描、投影、嵌套循环连接、排序等。
- 实现 DML：`INSERT/DELETE/UPDATE`，并在存在索引时维护索引条目。
- 实现测试要求的输出格式与错误处理语义（失败输出 `failure`）。

### 2. 系统架构（Volcano Model）

系统采用火山模型：查询计划由一棵算子树表示，叶子为扫描算子，内部结点为投影/连接/排序等算子。每个算子通过统一接口向父算子“拉取”下一条记录，实现算子间解耦与组合。

### 3. DDL 与元数据管理（SmManager）

- **数据库目录与元数据文件**：数据库以目录形式存在，`DbMeta/TabMeta/IndexMeta` 序列化到元数据文件中；`open_db` 读取并重建句柄缓存；`close_db` 写回元数据并关闭所有文件/索引句柄。
- **建表/删表**：创建记录文件并更新元数据；删表时关闭并删除记录文件，并同步处理表上索引文件。
- **建索引/删索引**：创建索引文件后对既有记录进行回填（backfill），保证“先有数据后建索引”场景可用。

### 4. 主要执行算子实现

- **SeqScan**：基于 `RmScan` 迭代器遍历记录，逐条评估谓词条件并输出满足条件的元组。
- **IndexScan**：根据优化器选择的索引列与条件生成索引范围，利用 `IxScan` 遍历叶链表并回表取记录，保证输出顺序稳定。
- **Projection**：按选择列从子算子输出记录中拷贝字段，构造新记录。
- **NestedLoopJoin**：对左表每条记录扫描右表并评估连接谓词，生成连接结果（适用于两表连接的基线实现）。
- **Insert/Delete/Update**：将逻辑操作映射为对 `RmFileHandle` 的物理修改，并同步更新索引条目；在错误时向上抛出并由执行管理器输出 `failure`。

### 5. 计划生成与索引选择

优化器在可用索引条件下优先选择 IndexScan，以降低扫描成本并满足部分测试对输出顺序的要求；当条件匹配单列索引的范围谓词（`<,<=,>,>=,=`）时可生成对应的索引扫描边界。

### 6. 实验与结果

依据实验文档脚本进行黑盒 SQL 测试：

- `basic_query_test1~5`：覆盖表/索引 DDL、单表查询、更新删除与多表连接。
- `query_unit_test.py`：可对单个 SQL 用例回归验证。

实验结果满足测试对输出格式与正确性的要求，且在存在索引时具备更稳定的输出与更高的执行效率。

### 7. 小结

Lab3 将前两次实验的存储与索引能力提升为可执行的查询系统，为 Lab4 并发控制提供了“事务内 DML/Scan 的真实执行路径”和可观测输出通道。

---

## Lab4 并发控制实验报告

### 摘要

本实验面向 Rucbase 数据库系统实现基于封锁的并发控制与事务管理，目标隔离级别为**可串行化（Serializable）**。实现了**严格两段锁（Strict 2PL）**并采用 **no-wait** 死锁预防策略：当锁冲突发生时，请求锁的事务立即中止并回滚。针对附加实验中的**幻读（Phantom Read）**，本实验实现了 InnoDB 风格的 **next-key lock（记录锁 + 间隙锁）**与**插入意向锁（insert intention）**：范围读获取 GAP_S（共享间隙锁），插入获取 GAP_IX（插入意向间隙锁），两者冲突从而阻止范围内插入；在**无可用索引**的情况下，顺序扫描退化为申请**表级 S 锁**以保证无幻读。实验结果表明：事务提交/回滚、并发控制与幻读测试均通过，且回滚具备清晰的可观测语义（abort 输出），系统在保证正确性的同时保持尽可能高的并发度。

---

### 实验背景与目标

并发执行能够显著提升系统吞吐，但若缺乏正确的并发控制，将产生**脏写、脏读、丢失更新、不可重复读、幻读**等异常，破坏事务隔离性。本实验按照实验文档要求实现：

- **事务管理器（TransactionManager）**：支持 begin/commit/abort，维护事务状态与写集合，用于回滚。
- **锁管理器（LockManager）**：支持表级锁、行级锁与表级意向锁，实现两段锁协议；采用 **no-wait** 解决死锁。
- **索引相关附加项**：支持 index_scan、索引维护与建索引回填（backfill）。
- **幻读规避（附加实验）**：在存在索引时使用**间隙锁**规避幻读；无索引时采取保守的表锁策略。

---

### 相关概念与问题定义

#### 严格两段锁（Strict 2PL）

严格两段锁要求事务在执行阶段只增不减地申请锁（Growing），并且**直到 commit/abort 才释放全部锁**。其性质包括：

- **可冲突串行化**：严格 2PL 能保证调度可串行化。
- **严格性（Strictness）**：写锁持有到事务结束，从而避免脏读/脏写。

#### No-Wait 死锁预防

no-wait 策略规定：当锁请求与已授予锁冲突时，请求方**不等待**，直接 abort。该策略：

- **避免死锁**：无等待则不会形成等待环；
- **代价**：冲突高时 abort 增多，但实现简单且符合实验要求。

#### 幻读（Phantom Read）

幻读指同一事务中两次执行相同谓词的查询，第二次读到了**新插入/删除**导致的记录集合变化。例如：

- T1 执行 `SELECT * FROM t WHERE k BETWEEN 10 AND 20;` 得到集合 A
- T2 插入 `k=15` 并提交
- T1 再次执行同一查询得到集合 A∪{k=15}，出现幻读

要在可串行化隔离级别下规避幻读，需要对谓词范围的“空隙”施加约束，典型方法包括谓词锁、索引范围锁（next-key lock）或保守表锁。

---

### 总体设计

#### 多粒度锁与锁模式

本实验采用多粒度锁，资源粒度包括：

- **表（TABLE）**：支持 IS / IX / S / SIX / X
- **记录（RECORD）**：支持 S / X
- **间隙（GAP）**：支持 GAP_S（共享间隙锁）/ GAP_IX（插入意向间隙锁）

其中表级意向锁用于表达“将在更细粒度上加锁”的意图，从而与表锁形成一致的层次约束。

#### 兼容性与升级策略（概述）

- **表锁兼容矩阵**：遵循经典多粒度锁矩阵（IS 与 S 可兼容；IX 与 S 不兼容；X 与任何锁不兼容等）。
- **记录锁**：仅允许 S-S 兼容。
- **间隙锁（InnoDB 风格）**：
  - GAP_S 与 GAP_S **兼容**
  - GAP_IX 与 GAP_IX **兼容**（允许多个插入者在同一 gap 竞争插入）
  - GAP_S 与 GAP_IX **不兼容**（范围读阻止范围内插入）
- **锁升级**：同一资源上允许从弱锁升级到强锁；若升级与其他事务冲突，按 no-wait 策略中止。

#### 严格 2PL 的落地位置

- **读路径**：在 `get_record` / scan 执行过程中申请 S 锁（以及必要的 IS/S 表锁）。
- **写路径**：在 `insert/delete/update` 之前申请 IX 表锁与 X 行锁（以及必要的 gap 插入意向锁），并将写操作记录到 `write_set_` 用于 abort 回滚。
- **释放锁**：仅在 `commit/abort` 统一释放，满足 Strict 2PL。

---

### 关键难点：旧方案为何会产生严重幻读，以及本次如何修复

#### 旧方案回顾：用“锁后继记录”模拟间隙锁

此前实现中，为规避幻读尝试了“近似间隙锁”的做法：在 `index_scan` 中读取到某条记录后，额外对其**后继记录**加锁，希望用“锁住后继”来间接保护两者之间的 gap。

该方案存在根本缺陷：**记录锁并不锁定键值区间**。对后继记录加 S/X 锁，只会阻止该后继记录被并发修改/删除，并不能阻止在两者之间插入新键值。B+Tree 插入过程并不需要获得后继记录的记录锁（它依赖页面 latch/结构修改锁等内部机制，而不是事务级 record lock），因此插入事务仍可成功插入落在 gap 内的新键。

#### 旧方案导致幻读的典型调度（存在索引）

设表 `t(k)` 上有索引，已有键：10，20，30。

- T1：`SELECT * FROM t WHERE k BETWEEN 10 AND 20;`
  - 读取 10、20，并“额外锁住”后继记录 30（试图保护 (20,30)）
  - 注意：此时 **(10,20)** 之间的 gap 并未被锁定
- T2：`INSERT INTO t VALUES (15);`
  - 15 落在 (10,20) 的 gap 内
  - 由于 T1 仅持有 10/20/30 的记录锁，**并没有任何资源与“gap (10,20)”冲突**
  - T2 成功提交
- T1：再次执行相同查询，读到 15，产生幻读

此外，旧方案对“范围端点/无穷端”也无法覆盖：例如 `k < 100` 且当前最大键为 30，“后继记录”不存在，无法锁住 supremum gap，从而插入 `k=80` 仍会导致幻读。

#### 旧方案回顾：无索引 SeqScan 仅加 IS（意向共享锁）

更严重的问题出现在**无索引**的顺序扫描：此前在 `seq_scan` 中只申请了表级 **IS**，而没有申请表级 **S**。

IS 的语义是“我打算在更细粒度上加 S 锁”，它与 IX/SIX/X 等写意向并不冲突（典型矩阵中 IS 与 IX 是兼容的）。因此：

- T1：顺序扫描 + IS（仅表达意向，不阻塞写入）
- T2：插入/更新/删除通常会申请 IX（甚至 X），与 IS **兼容**

结果是：T1 扫描期间，T2 仍可插入满足谓词的新记录，T1 第二次扫描看到更多记录，发生幻读。由于顺序扫描缺乏索引键空间，旧方案也无法在“键区间”层面加锁，导致幻读问题尤为突出。

#### 本次修复：InnoDB 风格 next-key + insert intention（有索引）

本次实现采用更严格、可证明正确的索引范围封锁：将“gap”提升为一等锁资源，提供两类 gap 锁：

- **GAP_S（共享间隙锁）**：范围读持有，用于阻止范围内插入
- **GAP_IX（插入意向间隙锁）**：插入/可能改变索引键值的更新持有

##### 核心思想：用“gap 资源”精确表示键区间

我们将一个 gap 抽象为“某个索引键的前驱到该键之间的区间”，并用该键（或上界哨兵）作为 gap 的标识。范围扫描时：

- 对扫描到的每个索引键，申请该键对应 gap 的 **GAP_S**
- 对范围的上界“fence”（下一键或 supremum）也申请 **GAP_S**

插入时：

- 在确定插入位置后，找到其**后继键（successor）**，对“successor 对应的 gap”申请 **GAP_IX**

由于 **GAP_S 与 GAP_IX 不兼容**，插入必然与正在进行的范围读冲突，在 no-wait 策略下插入事务立即 abort，从而消除幻读。

##### 这与“锁后继记录”方案的本质差异

- **旧方案**：锁的是“记录实体”，无法表达谓词范围  
- **新方案**：锁的是“键空间区间（gap）”，直接对谓词范围施加约束  

因此新方案对任意范围谓词（含端点/无穷端）均能覆盖，符合 next-key lock 的设计初衷。

#### 本次修复：无可用索引时退化为表级 S 锁（SeqScan）

当查询无法使用索引（无索引或优化器无法命中索引条件）时，系统无法构造精确的 gap 资源集合。为保证可串行化与无幻读，本次实现采取保守但正确的策略：

- 顺序扫描开始时申请表级 **S 锁**

表级 S 与 IX/X 不兼容，因此能阻止并发插入/更新/删除进入表，从而消除幻读。虽然该策略降低并发度，但在“无索引无法细粒度封锁”的条件下是必要的正确性兜底；且在存在索引时系统优先走 index_scan + gap lock 路径以获得更高并发。

---

### 具体实现

#### 事务管理器：begin/commit/abort 与回滚

- **begin**：创建事务对象，初始化 `write_set_`/`lock_set_`，设置状态为 GROWING，并加入全局 `txn_map`。
- **commit**：
  - 按 Strict 2PL 统一释放锁
  - 清理 `write_set_`（释放写记录资源）
  - 设置状态为 COMMITTED 并从 `txn_map` 移除
- **abort**：
  - 逆序遍历 `write_set_` 执行物理 undo（INSERT→删除记录；DELETE→插入原记录；UPDATE→恢复旧值）
  - 同步维护索引（保证“数据页与索引”的一致性）
  - 释放锁、清理资源、置状态为 ABORTED

#### 锁管理器：统一锁表 + no-wait

- 扩展锁资源标识 `LockDataId` 支持 `TABLE / RECORD / GAP`。
- 在 `lock_table_` 中统一管理不同粒度锁请求队列。
- **no-wait**：冲突即抛出 `TransactionAbortException`，由上层捕获并回滚事务。

#### 执行层/存储层加锁点

- **行锁**：`RmFileHandle::get_record/insert_record/delete_record/update_record`
- **表锁/意向锁**：DML/DDL 前置申请（例如 insert/update/delete 申请 IX；create/drop 申请 X）
- **gap 锁**：
  - `IndexScanExecutor`：范围扫描对 gap 申请 GAP_S（含上界 fence）
  - `InsertExecutor`：插入前对目标 gap 申请 GAP_IX（insert intention）
  - `UpdateExecutor`：若更新会改变索引键值，则对新键落点的 gap 申请 GAP_IX
  - `SeqScanExecutor`：无索引时申请表级 S（兜底防幻读）

#### 工程性问题修复（保证可回滚与可维护）

- **避免“脏索引状态”**：Delete/Update 在成功拿到必要的 X 锁后才执行索引删除/插入，防止 no-wait abort 时出现部分索引更新。
- **索引回填**：`create_index` 后扫描现有记录回填索引，保证建索引对历史数据生效。
- **资源管理**：DML key buffer 使用 `std::unique_ptr<char[]>` 避免内存泄漏；服务端请求上下文采用 RAII 清理。

---

### 正确性分析

#### 严格 2PL ⇒ 可串行化与严格性

事务在执行中申请锁且直到 commit/abort 才释放，满足 Strict 2PL。根据经典结论：两段锁协议保证冲突可串行化；写锁持有到结束保证严格性，因此脏读/脏写被排除。

#### No-Wait ⇒ 无死锁

no-wait 策略下事务不会进入等待队列，因此系统不会形成等待环，死锁被预防。代价是冲突场景下事务会更频繁 abort，但由 abort 的物理 undo 保证原子性与一致性。

#### Next-Key + Insert Intention ⇒ 无幻读（有索引）

对于任意索引范围谓词，范围扫描持有覆盖范围的 GAP_S（并包含上界 fence），插入必须获取目标 gap 的 GAP_IX；两者冲突时插入立即 abort，因而扫描事务在生命周期内观察到的谓词结果集保持稳定，不发生幻读。

#### 表级 S 兜底 ⇒ 无幻读（无索引）

顺序扫描在表级申请 S 锁，阻止所有需要 IX/X 的写事务进入表，从而在扫描事务期间谓词结果集不被插入/删除改变，确保无幻读。

---

### 实验与结果

#### 测试方法

依据实验文档提供的脚本与用例进行回归，重点覆盖：

- **事务管理**：`commit_test`、`abort_test`、`commit_index_test`、`abort_index_test`
- **并发异常**：`concurrency_read_test`、`dirty_write_test`、`dirty_read_test`、`lost_update_test`、`unrepeatable_read_test`、`unrepeatable_read_test_hard`
- **幻读附加**：`phantom_read_test_1~4`

#### 测试结果汇总

| 测试类别 | 覆盖点 | 结果 |
| --- | --- | --- |
| 事务管理 | commit/abort | 通过 |
| 索引事务附加 | commit_index/abort_index | 通过 |
| 并发控制 | 脏读/脏写/丢失更新/不可重复读 | 通过 |
| 幻读附加 | phantom_read_test_1~4 | 通过（使用 gap lock 达到满分策略） |

#### 结果讨论

- **正确性**：通过 next-key + insert intention，使幻读用例中“范围读 vs 插入”冲突被精确捕获并在 no-wait 下快速中止写事务。
- **并发度**：
  - 有索引时仅锁定必要的 gap 与相关记录，并发度优于表锁；
  - 无索引时表级 S 锁是保守兜底，牺牲并发换取正确性。

---

### 结论与展望

本实验实现了严格 2PL 的事务并发控制框架，并以 no-wait 方式预防死锁；通过将 gap 资源纳入统一锁表并实现 InnoDB 风格 next-key 与插入意向锁，系统在索引可用场景下能够以较高并发度规避幻读；在无索引场景下采用表级 S 锁保证可串行化，修复了旧方案“SeqScan 只加 IS 导致严重幻读”的根本问题。

后续可进一步改进方向：

- **更精细的谓词锁/范围锁**：在无索引场景减少表锁退化带来的并发损失；
- **更完整的 WAL/恢复语义**：补齐 commit/abort/update/delete 日志记录并严格验证崩溃恢复；
- **更丰富的锁优化**：如锁压缩/锁升级阈值、热点 gap 的冲突统计等。

---

## 参考文献

1. Rucbase Lab1 存储管理实验文档：`docs/Rucbase-Lab1[存储管理实验文档].md`  
2. Rucbase Lab2 索引管理实验文档：`docs/Rucbase-Lab2[索引管理实验文档].md`  
3. Rucbase Lab3 查询执行实验指导：`docs/Rucbase-Lab3[查询执行实验指导].md`  
4. Rucbase Lab3 查询执行实验文档：`docs/Rucbase-Lab3[查询执行实验文档].md`  
5. Rucbase Lab4 并发控制实验文档：`docs/Rucbase-Lab4[并发控制实验文档].md`  
6. Gray, J., & Reuter, A. *Transaction Processing: Concepts and Techniques*. Morgan Kaufmann.  
7. Graefe, G. *Query Evaluation Techniques for Large Databases*. ACM Computing Surveys, 1993/1994（火山模型/迭代执行范式参考）。  
8. MySQL/InnoDB next-key lock 与 insert intention lock 相关文档（概念参考）。  
