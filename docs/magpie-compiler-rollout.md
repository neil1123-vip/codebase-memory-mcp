# Magpie 编译器事实整仓验收

日期：2026-11-15。当前源码语义版本：33。第三阶段已接入 Go schema 2 / 3 / 4 和
TS schema 2 的有界部分增强；整仓输入没有缩减。TS 的完整 Program 和真实诊断
保留，当前仅接受经过独立词法复核的局部直接目标。完整类型与回调导出、默认
Node x64 容量及真实宿主声明环境仍未完成，不能把本轮部分增强称作完整编译器覆盖。

## 当前版本的收益归因

同一 Build 7 程序完成 native、Go-only、TS-only 和双工具缺失四轮整仓测量，
复用已验收的 combined par 数据库，没有重复 combined。四轮均正常退出，
没有 timeout 或残留进程；原 300 s / 6 GiB 聚合 Job commit 门保持不变。
每轮五棵冻结输入树的 49,908 个文件前后相同。

| 模式 | 耗时 s | Job 峰值 commit B |
| --- | ---: | ---: |
| native | 50.5374195 | 1,755,910,144 |
| Go-only | 111.9558701 | 2,656,038,912 |
| TS-only | 65.2527078 | 1,771,712,512 |
| 双工具缺失 | 55.6445226 | 1,783,209,984 |

五库的 7,454 个源码与控制文件、7,421 个调用文件、718,341 个站点完整保留，
包括 `::missed` 项目。combined 的完整站点、逐文件摘要、调用文件标志和
CALLS 重数恰好等于两种语言单独增强的组合。双工具缺失明确降级，事实站点为零，
完整节点、边属性及重数与 native 全等。

Go 新增 1,237 个内部目标、撤回 832 个、改指 5 个。全部新增和改指均核对
精确声明锚及完整变体：996 个直接 caller 边、204 个不建自边的递归调用、
42 个经当前 File 节点投影的包级调用。撤回分为 97 个动态调用、420 个非唯一
或歧义声明、101 个类型转换和 214 个外部目标；另分层核对 24 个外部样本。
首版审计把自调用、File 投影及嵌套调用别名误判，原失败完整保留；修订版按
生产代码的完整 occurrence 契约通过，没有修改生产程序。

TS 使用本轮实际缓存和持久化上下文核对全部 2,056 个候选：2,043 个精确、
唯一且无歧义的目标，另 13 个明确拒绝。31 个新增、7 个撤回均在候选范围内，
没有改指；17 条原诊断和 partial 状态保留。证据及独审位于
`.tmp-compiler-rollout/stage3-attribution-20261113/attempt-1/`。
该结果证明当前 producer 与图谱投影的一致性；外部目标仅抽样，不构成独立
编译器真值，也不验收 Go 生命周期或 TS 完整类型、回调和宿主环境。

## 长根路径下的 Go 投影预算

当前全 Go 生命周期的首轮 N1 正常退出，但事实消费在第 72 个 chunk 降级为
`chunk_consensus_projection_budget_exceeded`，验收脚本正确拒绝。独立只读诊断
复现了原 315 个片段的失败：较长项目名前缀使声明目录 arena 几何扩容，
加上同时驻留的排序表和别名表，投影峰值为 75,393,510 B，超过原 64 MiB 门。
原 N1、旧源码和失败诊断均保留，没有执行该轮源码变更。

生产修复按每个字符串的实际对齐长度一次分配完整声明目录，并在生成 consensus
后释放排序表，再从保留的 children 建立每条原始记录的 whole/callee 别名。
全部 variant、缺失与冲突判定保留；排序表和别名表按分阶段峰值计费，
真实 alias 冲突仍单独计费，64 MiB 上限没有增加。既有预算回归增加 64 KiB
QN，仍要求无冲突精确目标通过、真实冲突超限拒绝。

Build 9 使用原 UBSan trap 参数构建成功，全部编译输入前后相同。
原生五组 82 项及六个独立 Job 的全部 17 项 pipeline 回归通过；
1 项原有 Windows 符号链接测试跳过。完整只读消费使用原失败现场的 index、
全部片段及唯一 canonical-root 数据库声明图，结果如下：

| 输入或结果 | 数量 |
| --- | ---: |
| 输入文件 / 选中文件 / 未选中文件 | 5,610 / 5,360 / 250 |
| 完整 package variants / chunks / fragments | 218 / 215 / 315 |
| 校验及消费站点 | 487,078 |
| 精确内部 / 外部 / unknown | 145,024 / 264,092 / 77,962 |

解析 Job 耗时 13.6038868 s，峰值聚合 commit 293,572,608 B；正常退出、
无 timeout 或残留进程，原 300 s / 6 GiB / flags 8704 均生效。
五棵冻结树、原私有源码及 Git、analysis build cache、整轮 runtime、
只读数据库和所有绑定输入前后相等。该探针没有重新索引、运行 producer、
编译或执行目标代码，也没有写数据库。

构建和回归证据位于 `go/compact-native/build-9/` 及
`chunk-gates-compact-*-9.*`，完整消费位于
`stage3-current-lifecycle-20261113/attempt-1/diagnostic-2/`。
这接受当前修复的全片解析与消费；首轮失败仍保留。

随后 `stage3-current-lifecycle-20261113/attempt-2/` 使用同一 Build 9 完成冷、
再次、原生基线、注释变更后的现有库及新库、直接 producer、精确令牌恢复和
恢复后的原生及 producer 验收。全部 8 个 Job 正常退出，无 timeout 或残留；
原 300 s / 6 GiB / flags 8704 保留，最长 113.9205076 s，最高聚合 commit
4,712,083,456 B。五棵冻结输入树的 49,908 个文件保持不变。

变更恰好影响 retained ImportMap 反向闭包中的 6 个选中变体；全部 218 个包键、
成员、5,610 个 manifest 项及 native/direct context 均桥接。恢复使用真实
changed-audit SHA，源码恢复原始字节。恢复库与基线的 11 组完整 canonical
摘要相等，6 组实际 SQL 双向差集均为零，包含全部项目、边重数及覆盖诊断。
恢复后的 315 个片段又经独立解码，487,078 个不同站点、全部 variant 行及
完整上下文与 cold 相等；源码、Git 和缓存树完整实扫通过。

接受本轮当前程序的 Go 注释变更与恢复生命周期。v2 仍重建全部 218 个包，
warm 相等不证明选择性事实缓存复用；本轮也不证明外部模块语义变化。
最终机器审计 SHA-256 为
`8dc4e47da9efe28a6ebe3c9573764d2cb20c1e1f001969b0967c1ee15ecb8b68`，
独立报告 `attempt-2/restored-independent-review.md` 的 SHA-256 为
`17044ac19408a315debe320e7998cd77ab9cb9f889ebb533f3cdabda3eed9e93`。
没有执行目标代码，完整第三阶段仍为 false。

外部依赖语义补验的 `stage3-external-semantic-20261114/attempt-1/`
已准备并复制 17 个私有 x/term 文件，共 53,816 B；没有复制共享源码。
首个 producer Job exit 0、5.9774124 s、峰值 commit 268,693,504 B，
无 timeout 或残留，RSS 采样读取失败 3 次；事实验收 exit 1。
`go list -e` 实际只返回一个含 Error 的对象，未选中任何包，不能以命令
exit 0 判定成功。原因是 harness 将 Windows 绝对 use 路径写为正斜线，
Go workspace 的模块根字符串比较没有匹配实际目录。失败现场冻结，
没有修改依赖语义、运行 native 或生成数据库；修订将在新 attempt 使用
相对 use 路径并在调用 helper 前拒绝 metadata 错误。这不是已验收的
外部模块语义变化，也没有改变生产 helper。

`attempt-2/` 的相对 use 路径修正及 metadata 前置门经独审，
49 项离线自检通过；准备与 17 文件私有副本物化通过。新的 cold Job
在 helper 启动前被前置门拒绝：离线 workspace 求解缺少
`github.com/go-ole/go-ole@v1.3.0` 所要求的 `golang.org/x/sys@v0.1.0`
模块元数据，`GOPROXY=off` 禁止查询。Job exit 1、4.9097237 s、
峰值 commit 1,387,958,272 B，无 timeout 或残留，RSS 采样读取失败 26 次。
原始输入与私有原始语义均未变；未运行 helper、native 或语义修改。
该轮同样冻结，先只读调查完整元数据闭包，不因第二次失败盲改重跑。

固定离线 seeds 经只读检查缺少该版本元数据，停止 workspace 重试。
替代补验使用 `GOWORK=off` 和私有旁置 mod/sum，保留原始模块文件。
helper 新增单个绝对 `.mod` 参数白名单，并将旁置 mod/sum 显式纳入配置、
缓存指纹及两次输入漂移门；真实 `go env GOMOD` 仍指向原模块文件。
真实小夹具核对本地 replace 解析、mod/sum 分别变化后的失效及原文件不写，
两项针对性测试通过。整包 39 项通过、1 项原有 Windows symlink 跳过，
另 25 个子用例通过，独审无剩余发现；没有重复已验收的 Build 9 回归。
新 helper 为 9,062,912 B，SHA-256 为
`f38bfd2b0986bffd30cbcd871b3a33892a23f7ada0da3107f3810daad18b537a`。
这些结果不代表真实 Magpie 外部语义变化已经验收；新补验的独立 key oracle
还须显式绑定旁置 mod/sum，不能根据 `GOMOD` 推断旁置路径。

新 `modfile-1/` 准备脚本经 64 项纯数据自检和独审，准备及 17 文件物化通过。
首次 cold 完整通过，独立 oracle 显式核对旁置 mod/sum/vendor、5 个 context
摘要和全部 218 个递归包键。Job 为 29.8036199 s、峰值 commit
1,861,623,808 B，exit 0、无 timeout 或残留，RSS 读取失败 23 次；
全部产物 30,708,814 B，低于原 32 MiB 门。native-baseline 为
89.0407394 s、2,715,496,448 B，11 组 canonical、6 组 SQL 双向差集及
完整 producer/native 桥接均通过独审。635,645 是 variant 站点行数，
487,078 是不同物理位置数；新旧 cold 的 315 份解码事实逐份相同。

私有 x/term 的 `IsTerminal` 从函数声明改为函数值变量，未改共享源码。
producer-changed 为 30.4216528 s、1,857,880,064 B；独审确认恰 4 个包键、
2 个事实片段变化，214 个包键及其余 313 份解码片段相同。8 个变体调用见证
精确从 static/function 变为 function_value/global，context 仅 exports 与
dependencies 摘要变化；总产物 30,708,844 B，原预算保持。

native-changed 为 72.5061117 s、1,895,206,912 B，增量识别 4 个包、
191 个种子文件，未触发 build-context 或 membership 全量回退；
native-fresh 为 92.7248895 s、2,771,001,344 B。两 Job 均 exit 0，无 timeout
或残留，RSS 采样读取失败分别为 37、44 次。但 `audit-changed` 在完整结果
相等门失败：增量库的 grouped edge identity 及 edge properties 各比新库少
11 行，其余 9 组摘要相同。独立 SQL 差集确认缺少的均为 `SIMILAR_TO`，
没有多余边，诊断前后数据库输入相同。源码核对发现 closure repair 的代理节点
未保留未变函数的 `fp`，全局 similarity 重算因此只看到变更函数；补丁路径
又过滤了双旧 ID 的重算关系。修复只保留 Function/Method 已有的文本指纹，
在补丁事务中清除旧集合，并允许双旧 ID 的重算相似边写回；零产出也清除，
删除失败回滚。Build 10 的原代码红测按预期得到 1 条而非 3 条，exit 1，
不能记为通过。Build 11 的同一回归扩为注释变更、缩短变更函数、再缩短另一
函数三个阶段，分别得到 3、1、0 条；全部端点和属性逐阶段等于 fresh full。
绿测为 17.2108533 s / 336,982,016 B，6 项相邻回归为
62.7662735 s / 295,608,320 B，均正常退出、无 timeout 或残留，输入摘要不变。
新程序为 433,202,688 B，SHA-256 为
`41e0bedfe4a272aa49fecf01669bc4a811a08522435bdc0c353e6d7e601a25cf`。
该修复随后在新 `modfile-2/` 完成真实外部依赖语义变更和恢复闭环，
旧失败现场保持冻结。基线、变更现有库、变更新库分别为 86.3121546 s /
2,775,527,424 B、69.3203821 s / 1,971,339,264 B、86.5207588 s /
2,720,137,216 B。变更仍恰好影响 4 个包键、2 个片段和 8 个调用见证，
其余 214 个包键相同；变更库与新库的 11 组 raw canonical 全等，
6 组 SQL 双向差集均为零，没有新增归一化。独立审计确认原缺失的
11 条 `SIMILAR_TO` 端点及原 properties 全部恢复。

使用已审计的真实 changed-audit SHA 恢复私有 x/term 后，native-restored
为 73.441891 s / 1,901,621,248 B，producer-restored 为 29.9040942 s /
1,849,348,096 B。完整 7 个 Job 均正常退出、无 timeout 或残留，
原 300 s / 6 GiB / flags 8704 不变。恢复库与冻结 oracle 的 11 组 raw
canonical 全等、6 组 SQL 双向差集全零；恢复 producer 的全部 315 个解码
片段、218 个包键及 5 个 context 摘要与 cold 相等，635,645 个 variant 行
对应 487,078 个不同物理站点。749 项准备绑定及全部源码、Git、冻结输入树和
最终缓存连续性经独立复核。最终独立报告为
`modfile-2-restored-review-1/review.result.json`，SHA-256 为
`7cd5b530946bb26c619c6eaba45b9fc715cc08e52ad8c5f1e7a10f08eef6873d`。
本轮接受外部依赖语义变更与恢复生命周期；仍不证明选择性事实缓存复用，
没有执行目标代码，完整第三阶段仍为 false。

## TS 完整 Program 的范围输出实跑

`ts/stage3-rich-20261113/draft-7/` 保留同一个完整 Program，按稳定 AST preorder
划分最多 256 个 occurrence 的输出范围，采集与复核分别使用单次游标。没有拆
Program、删除 roots 或注入类型桩。held Type/Signature 与 fresh-query Type
保留两个严格原始身份域，不按结构或数字 ID 合并。

prepare、toy 和独立静态审查通过；独审另构造 49 个无 Program 的坏账本负例，
并核对 3 组 held + query 合计 20,000 行的首次拒绝边界。实际 prepare/toy 的
226 次输入重哈希均相等。这些检查不代替完整输入实跑。

唯一完整实跑退出 1，耗时 19.9986552 s、CPU 37.796875 s，聚合 Job 峰值
commit 为 712,732,672 B；没有宿主 timeout 或残留。原 28 / 29 / 30 s、
512 MiB old-generation、6 GiB Job commit 和累计 32 MiB 输出门保留。
本次的 20,000 个身份及 100,000 个 occurrence units 是活动范围上限，
不代表旧单快照格式的全 Program 累计限额已经通过。

本轮仅保存 100 个完整范围、92 个完整源码，包含 3,728 个调用、2,049 个声明、
545 个 callback units 和累计 262,553 条 Type 记录。逐片展开总量为
57,735,418 B，保留的 gzip 为 4,433,138 B、proof 为 139,020 B；
原累计输出门计 gzip、proof、index 及运行证据，展开量另列为累计工作量。
独审逐片复核成员、摘要、范围连续性、实际计数、精确字节和类型边账本，均相等。
全部 8,680 个快照文件及 113 个静态输入绑定前后不变。

没有 `real.result.json` 或成功 seal。Worker 的 error 事件先丢失 code/stack，
非零 exit 又覆盖成通用错误，故实际退出原因未知，不能认定为 OOM。独立
EventEmitter 复播确认该错误通道缺陷；旧失败和全部片段保留。最后完成的是
`internal/gui/assets/webfonts.js`，下一候选是 `provlinks.js`，但不能据此
定位实际失败的源码或 AST。完整 1,517 个源码、257,642 个调用、末端身份复核及
完整范围 index 均未完成。

失败证据独审 SHA-256 为
`dec566d6ef50fba4721951faafc28649e6c90c8273e6f7ad80061111b73c949d`。
该草案尚无生产 TS range 协议、完整单文件 native view 或调用 authority。
`dispatch=unpublished` 不能直接转换成 unknown 后覆盖既有 native 解析；
完整第三阶段继续为 false。

后续 `draft-8/` 仅修复错误保留、追加计入 proof 的实际堆观测，并缩短
verify/recount 后本范围 raw witness 的存活时间。私有 helper 还避免创建
1,459 张该路径不消费的 UTF-8 表，共 78,518,624 B Uint32 backing allocation；
独立的诊断位置转换保留，生产 helper 没有据此改变。prepare、toy 均一次通过，
8 个合成 Program 的非资源字段与 draft-7 全等；实际 270 次绑定检查相等。

唯一实跑仍失败，但这次明确保留了 `ERR_WORKER_OUT_OF_MEMORY` 和 Node 原始
堆栈。Worker exit 为 1，没有父级 termination request 或宿主 timeout；
耗时 20.6473753 s、CPU 39.546875 s、Job 峰值 commit 631,111,680 B。
这只确认 draft-8 本次的 JS heap 耗尽，不能追溯替 draft-7 定因。

本次完成 107 个范围、98 个源码、4,449 个调用、2,264 个声明和 641 个 callback
units，累计 Type 记录 295,986 条。展开量 65,163,753 B、gzip 4,984,620 B、
proof 167,322 B。最后一个成功范围观测 heapUsed 532,163,460 B、
heapTotal 558,276,608 B、heap_size_limit 562,036,736 B；这是压缩后的样本，
不代表峰值或 GC 后存活量。全部 8,680 个快照文件及 135 个输入绑定前后相等，
没有完整 result 或成功 seal。

该结果说明仅减少临时表和缩短范围内引用仍未满足完整输入容量。encoder 行逐出
不会清除 checker 的 node/symbol links、签名及类型实例化缓存。后续共享身份目录、
revision 或元数据磁盘复核必须另建契约并重验，不能将 scope-local view 与
seal 后 global latest view 混同，或以删除完整 roots 和上下文换取通过。

独立执行审计完整核对 107 个片段、全部输入绑定和快照，证据完整性通过，
实际 workload 仍失败。报告位于 `draft-8/execution-independent-review.md`，
SHA-256 为
`93e06a06db565f2cc5822bcdc34e54010827625da41b3ffbbebcefe261167e75`。

`draft-9/` 将完整 symbols、relations 和 closure 编码表落盘，保留原始
preverify、13,304 个 raw Symbol 和 1,517 个 SourceFile 身份。末端复核逐源码
读取，继续执行原 checker、模块、身份和 writer 闭包断言。三表、manifest、
scope、proof、index 和运行封装共同计入原 32 MiB 门，没有增加额度。

codec 的 41 个无 checker 负例及 18 个夹具通过，独立固定矩阵为 58 / 58 通过。
prepare 和 8 个合成 Program 通过；三表完整重建与旧行深度相等，6 个原始身份、
关系及闭包破坏反例均拒绝。三份被拒 codec、各次检查结果和失败记录保留。

唯一完整输入实跑仍失败，耗时 16.9856448 s、CPU 33.671875 s，Job 峰值
commit 为 636,444,672 B；没有 timeout、残留进程或父级 termination。
Worker 正常 exit 0 且收到 message，但 payload 为 legacy schema 1 的
`status:error`，原错误为 `Nonfresh Type query changed raw identity`。
父 driver 先保存错误 result，再因预期 bundle schema 不符而拒绝，未生成成功
seal。本轮不能归因为 OOM。

失败位置只确定到 `verify-root-queries`、source 104 的
`internal/gui/assets/app.js`、occurrence 范围 `[768,1024)`；失败范围已有
4,090 条 held Type、尚无 query Type。原错误没有记录具体节点和角色，不能据此
断言某种表达式就是根因。后续诊断须保留原查询顺序和断言，先取得具体 witness。

已完成前缀为 115 个范围、103 个完整源码、5,305 个调用、2,597 个声明、
733 个 callback units 和 321,254 条 Type 记录。raw 为 70,994,928 B，gzip 为
5,438,936 B，proof 为 180,027 B。失败账本中的 work 已包括未完成第 116 个
范围的工作量，不能将它当成第 115 份 proof 的 work 或抹去这部分工作。
最后成功范围的 heapUsed 为 526,839,676 B、heap_size_limit 为 562,036,736 B，
仍只是观测样本。全部 8,680 个快照文件及 169 个输入绑定前后相等。

独立完整解码三张留存表的 42,870 帧，13,304 个 symbols、29,334 个 relations
和 232 个 closure 与绑定的旧 effects 基线逐行深度相等，原始 JSON 字节也逐行
相等；1,517 个 source ranges 精确相同。物理三表及 manifest 共 9,446,727 B，
raw 为 12,850,735 B。错误 result 没有 `effects_bundle` 引用，故这些只是未封存
的留存文件，独审自行构造的本地 binding 不代表 producer 已成功发布 bundle。
报告 `draft-9/effects-execution-independent-review.md` 的 SHA-256 为
`1c7b6c5ebd839d5112a2fa70dff9f3ef72ed3b11ce6185a14d39ca62589cf2e9`。
执行独审逐片核对完整 115 份 gzip、proof、Type 边、计数和账本，结论为
“执行失败，证据完整性通过”；报告 `draft-9/execution-independent-review.md`
的 SHA-256 为
`61e4b5256a7a04c51d30b3ef8035e57d7728fd2488436d972193f103c9e00fb2`。
完整 TS 类型和回调导出、生产 range/native 接入及完整第三阶段仍未验收。

`draft-10/` 仅增加失败时的有界标量诊断，原查询顺序和身份断言保留。
唯一完整实跑仍失败，耗时 15.7319592 s、CPU 31.484375 s、Job 峰值 commit
624,668,672 B；Worker exit 0、message 收到但 payload 为 error，无成功 seal。
210 个输入绑定和全部 8,680 个快照文件前后相等，没有 timeout 或残留。
115 份 gzip 与 draft-9 逐字节相同；proof 的路径及 heap 采样变化，路径长度使
每行增加 1 B，共 115 B，不能将 proof 全文称为只变路径。

诊断与独立静态 AST 精确对接到 app.js 第 877 行、occurrence ordinal 847、
`argument:0`，表达式为包含两个对象字面量的数组。held 与 requery 的数组
Type 身份不同，元素 Type 身份也不同；它们的 target 和 Array symbol 相同。
该结果定位了失败，不足以支持“同 target 即通过”。独立执行报告 SHA-256 为
`8422048ae4d71ef2839f9a72c08b2e17934209f8ee7a3a8ef42c0d2c64e61a72`。

随后单个带真实 lib.es5 声明的合成 Program 保留原拒绝，直接读取已有 own-data
字段，不调用 Type getter 或增加 checker 查询。两份元素 Type 共享对象声明锚，
两个属性各自共享源 symbol 及稳定叶 Type 原始身份，属性的 fresh symbol 则不同。
这是严格 provenance 例外的候选证据，尚未修复或验收真实完整 Program。
探针 Job 为 0.5196965 s / 141,316,096 B，未执行目标代码。

另一个私有 block codec 候选将原完整三表按最多 64 KiB / 256 行分块，保留
原始 JSON 字节与 ordinal。42,870 行、1,517 个 source ranges 完整往返，
作者 87 项检查及独立损坏输入、取消释放和 cache 隔离检查通过。
213 个块连同 index 和 manifest 共 1,390,458 B；原 raw、加元数据 raw 及物理
32 MiB 门均保留。该新 profile 明确拒绝超过单块上限的行，并非旧格式的无条件
替代。独审报告 SHA-256 为
`609ef64129125c1b20ad070924ffc60e1ff2e8fd757cc65d58cf498738d8b6b8`。
尚未接入真实 Program、生产 range 或 native 消费者，完整第三阶段保持 false。

`draft-11/` 接入已审 block codec 和严格来源身份校验。新校验要求对象及属性
Symbol 绑定实际 AST、属性叶 Type 保持 raw identity；数组还要求同一泛型目标、
同一来源元素和实际变化的 fresh 后代。只允许已知懒计算缓存位的状态变化，
不合并 held/query 身份，两张图继续独立编码和复核，三类 observation 均保存
proof。75 项无 checker 正负例通过；源码独审 SHA-256 为
`48db5e2b5d6494193fa7de317733b998d37efd0050e49576cb3233d177c14cbf`。

准备 Job 通过，旧 toy 首轮失败，耗时 1.5478978 s / Job commit 1,707,921,408 B。
有效表及坏 writer 闭包已通过存储；失败发生在 missing-relation 负例的存储
预检：删除首条 module relation 并重编号后，夹具仍保留 `closure.reader=2`，
超过新的 1 条 relation。新 codec 正确提前拒绝，原语义负例尚未完成；
262 个输入绑定前后相等，原失败保留，不把它改记为回归通过。

独立执行的四个合成 Program 全部加载真实 lib.es5 及两个 decorator 声明，
严格 guard 和双图复核均通过，耗时 0.7965301 s / 158,429,184 B。
直接对象、括号对象各产生一份对象 proof，数组产生一份数组 proof，
条件表达式 raw identity 未变。原 toy 未通过，因此没有执行真实完整输入。

纯数据另测跨 scope 默认 gzip 批处理：全部 115 份原字节在 4 / 8 片模式均
精确往返，计入封装、索引、manifest 和原 proof 后，只节省 0.1481% / 0.3211%。
未据此改传输协议，也未按前缀平均值推算整仓通过或失败。该方向收益不足；
完整 TS 实跑、生产接入和完整第三阶段仍未验收。

`draft-12/` 仅修正 missing-relation 夹具的 reader 编号，原 codec、严格 guard、
关系破坏及原语义断言均保留。准备、8 个 toy Program、18 项 rich 及 6 项
stored mutations、9 项 range 和 39 项 ledger 反例、20,000 行边界与四个真实库
候选全部通过。实际 proof 片段为 raw 3,888 B / gzip 1,089 B，新增 proof
305 B 完整计费。执行复核及真实运行前源审均通过，未把旧失败改记为通过。

唯一完整实跑仍失败，12.3460892 s、CPU 19.765625 s、Job 峰值 commit
607,199,232 B；无 timeout、残留或 OOM。300 个输入绑定和全部 8,680 个快照
文件前后相等。严格 guard 在 source 60 的 `.github/ui-preview/record.mjs`、
范围 `[0,256)`、`argument:1` 对象实参拒绝，原因是
`stable property Type identity changed`。已完成 59 个范围、178 个调用、
593 个声明、32 个 callback units 和 73,376 条 Type 记录；raw 15,721,202 B、
gzip 1,251,793 B。失败 work 包含未完成范围，不能用完成前缀代替。

这是严格来源校验收紧后暴露的属性身份变化，尚未证明具体属性的变化原因。
源码包含嵌套 headers 对象，但不能仅凭语法认定它就是失败叶子。
数组候选通过不等于真实完整数组修复已验收；完整输入仍未越过该新拒绝点，
没有成功 seal，完整第三阶段继续为 false。

后续 `fresh-object-query/attempt-1/` 使用单个合成 Program 和真实 lib.es5、
两个 decorator 声明，保留原 strict 拒绝。拒绝后仅读取 own-data 描述符和
Map 原生 entries，深度最多 3，不调用 Type getter 或增加 checker 查询。
唯一变化的属性为嵌套 `headers`：两端 fresh Type 共享精确 initializer
的 Symbol 和声明，两个字符串叶仍为相同 raw Type；外层其余三属性也保持
raw identity。7 项假对象检查通过，getter 和额外 checker 查询均为零。

探针 Job 耗时 0.5497632 s、峰值聚合 commit 150,777,856 B，正常退出，
无 timeout 或残留，原 6 GiB / flags 8704 生效。该合成例没有执行目标代码，
也不能替代真实 fetch 上下文或证明 draft-12 现场一定是同一属性。它支持下一版
沿实际 initializer 建立有界源码树证明；尚未放宽 guard 或通过完整输入。

`draft-13/` 将此候选实现为有界属性 initializer 树：每层保留原 Symbol、
精确声明、AST property target 和成员顺序校验，稳定叶仍要求 raw identity。
最多深度 4、64 对对象、总计 256 个属性，每对象最多 64 个属性；分别跟踪
源码、held Type、query Type，拒绝循环和重复配对。Map 在展开前用原生 size
检查数量，拒绝时记录有界属性路径和深度，不新增 checker 查询或合并身份。

116 项假对象检查通过，包含原 75 项和新增边界、来源替换、getter、循环负例。
源码独审、准备、8 个 toy Program 和五个真实库候选通过；新增候选文本与
探针逐字相同，确实得到 2 对 distinct fresh 对象、1 个嵌套对、6 个属性、
5 个稳定叶及深度 1 的 proof，并通过 held/query 双图完整复核。
toy proof 片段为 raw 4,058 B / gzip 1,146 B，新增 proof 475 B 完整计费。
候选 Job 为 0.8146388 s / 172,068,864 B，无 timeout 或残留。完整输入仍待实跑，
不能把合成候选通过解释为真实 fetch 上下文、容量或完整第三阶段通过。

随后唯一完整实跑仍失败：11.9320402 s、CPU 20.046875 s、Job 峰值 commit
606,908,416 B，无 timeout、残留或 OOM。351 个输入绑定和全部 8,680 个快照
文件前后相等。已越过 record.mjs，完成 60 个源码、62 个范围、593 个调用、
782 个声明、96 个 callback units 和 99,569 条 Type 记录；raw 21,511,108 B、
gzip 1,684,303 B、proof 96,148 B，未完成范围的工作量继续保留。

新拒绝位于 source 61 的 `.github/ui-preview/seed.mjs`、`argument:0`、
对象 `[6610,6824)` 的 `$.rules`，原因是该属性的不同 Type 对应数组 initializer，
不在 draft-13 的嵌套对象规则内。原拒绝没有改为通过，不能仅凭源码数组外形
推断数组 target、元素来源或稳定叶身份。下一步核实 raw provenance，再考虑
复用已有数组证明到有界表达式树；完整输入、原 17 条诊断末端断言及 seal
仍未通过。

独审完整核对全部 62 片、351 个绑定和 8,680 个快照文件，三表 42,870 行、
213 个块与已审原始基线逐字节相等。原 59 片前缀中，仅一片的四个 observation
增加新 proof 字段；精确剥去这四个字段即可恢复全部旧 raw 字节。
真实 record.mjs 的原拒绝节点已通过，保存 `held:6564` / `query:1`、
2 对 distinct fresh 对象、1 个嵌套对、6 个属性和 5 个稳定叶的 proof；
该源码三个连续范围全部完成。报告 SHA-256 为
`9a63ce7f0eac4e2f38cf98627ad554670cfaf72c8497262c2d8b6390f613b072`。
结论为实际运行失败、保存证据完整性通过，不将前缀通过扩大为完整 Program 验收。

`nested-array-query/attempt-1/` 的单个真实 lib.es5 合成 Program 保留原
`$.rules` 拒绝，失败表达式与 seed.mjs 原片段逐字相同。own-data 结果确认
仅 rules 属性 Type 改变：数组 target 和 Symbol 原始身份一致，唯一元素 Type
虽不同，却绑定同一个确切对象字面量 Symbol、单声明和 valueDeclaration；
元素的 use 字符串与 agents 字符串数组，以及外层其余四属性，均保持 raw identity。
13 项假对象检查通过，没有 getter 或额外 checker 查询。

探针 Job 为 0.5588341 s / 150,921,216 B，正常退出，无 timeout 或残留，
原 6 GiB / flags 8704 生效。RSS 采样有 1 次读取失败，commit 门不受影响；
不能声称该次 RSS 采样完整。该证据支持把已有数组证明复用到有界属性 initializer，
尚未修改真实完整输入的验收结果。

`draft-14/` 将已有 Object / Array 来源证明复用到根及明确属性 initializer，
仍逐层核对精确 AST Symbol、声明、target 和稳定叶 raw identity；每层数组都须有
实际变化的 fresh 后代。原深度 4、64 对对象、256 个属性门保留，另以 64 个共享
expression nodes 计入数组 wrapper，原每数组 16 个元素门不变。137 项假对象检查、
原 8 个 toy Program 和 6 个真实声明库候选通过；原 116 项结果、12 个生成模块、
两个 PS 入口及旧嵌套对象 helper 均保持。toy 确认新增 proof 618 B 完整计费。

唯一整仓实跑仍失败：12.1887666 s、CPU 20.578125 s，Job 峰值聚合 commit
608,395,264 B；无 timeout、残留或 OOM。404 个绑定及全部 8,680 个快照文件
前后相等。RSS 有 1 次读取失败，不能称为完整峰值。完成 63 个范围、60 个源码、
763 个调用、868 个声明、125 个 callback units 和 115,956 条 Type 记录；
raw 25,121,097 B、gzip 1,944,871 B、proof 97,742 B。未完成范围的 work
及原错误完整保留，没有成功 seal。

真实 seed.mjs 的原 `$.rules` 节点 `[6610,6824)` 已通过：独立 held:5722 /
query:7，2 对 fresh 对象、1 层数组、3 个 expression nodes、7 个属性及
6 个稳定叶。新拒绝在同一源码下一范围 `[256,489)` 的 argument:2，
对象 `[20444,20480)` 为 `{ available_count: 0, credits: [] }`；
两端 ObjectFlags 均为 204944，严格 guard 拒绝尚未覆盖的语义位。
固定 TypeScript 5.9.3 源码确认额外 65536 是 `ContainsWideningType`，
参与 widening，不能掩码为缓存位。执行独审完整核对 63 片、404 个绑定及快照，
三表 42,870 行、213 个块与原始基线逐字节一致。本轮前 62 片剥去 4 个新增
proof 字段即可精确还原上轮 raw；其中 58 份 gzip 原字节未变。报告 SHA-256 为
`27d77d2bb511495afe4bc0f78f90e147cc5cab76e393c89c6dd50d41eb16406a`。
当前失败不是完整容量或完整类型、回调输出已通过的证据。

随后 `widening-object-query/attempt-1/` 保留原 strict 拒绝，用一个合成 Program
检查精确的 argument:2 表达式。两端对象 raw 不同、ObjectFlags 同为 204944，
但共享精确 AST Symbol 及声明；available_count 的 number Type 和 credits
的整个 Array Type 均 raw 相同。空数组只是稳定叶，没有新增空数组派生证明。
415 个绑定及 3 个实际声明库完整核对，13 项假对象检查通过，没有 getter 或
额外 checker 查询。

唯一探针 Job 为 0.5672852 s / 149,770,240 B，exit 0，无 timeout 或残留，
原 6 GiB / flags 8704 保留。执行独审 SHA-256 为
`a256879e9d1009fd40a3af6c519873e663f77eb44336fb6a12acab1a20055e24`。
该证据只支持审查精确 Object 语义组合 204944；不支持通用掩码、额外语义组合、
新数组规则或真实 seed.mjs 已通过的结论。

`draft-15/` 仅为 Object 谓词增加精确组合 204944，65536 仍参与两侧语义相等
比较；原 Array 谓词、proof 字段及全部来源和预算门保持。146 项假对象检查、
原 8 个 toy Program 及 7 个真实声明库候选通过；原 137 项结果保持一致，
toy 结果与 draft14 原字节相同。唯一整仓实跑仍失败：12.1525771 s、
CPU 20.578125 s、Job 峰值聚合 commit 615,669,760 B；无 timeout、残留或 OOM。
457 个绑定及全部 8,680 个快照文件前后相同。

本轮完成 68 个范围、65 个源码、998 个调用、992 个声明、174 个 callback units
和 134,404 条 Type 记录；raw 29,187,907 B、gzip 2,254,495 B、proof 105,636 B。
真实 seed.mjs 的两个范围均完成；原 widening 节点保留独立 held:5896 / query:8、
1 对 fresh 对象、2 个稳定叶和 1 个 expression 的 proof。新拒绝在 source 66
的 `internal/browserext/ext/cdp.js`、argument:2 对象 `[6506,6649)`；
`filter` 包含两种形状的对象字面量，推导为 union，原 guard 在 `$.filter`
深度 1 按预期拒绝。失败 work 和原错误保留，没有 seal，也未到原 17 条诊断末门。
该轮 union 的来源尚未证明，未扩大准入。
执行独审核对完整 68 片、457 个绑定和快照，前 63 片 raw / gzip 均与 draft14
原字节相同，三表保持原始基线。报告 SHA-256 为
`d60ad53f3cd4b8e5f12f2ad2564e16967764e0db8bfb8009ac34943c2bce1cac`。

随后 `union-array-query/attempt-1/` 使用精确失败表达式完成一次 own-data
探针，原 d15 拒绝保持。完整 469 个绑定包含全部 457 个 d15 runtime 绑定；
单合成 Program 加载实际 ES5 和两个 decorator 库。两侧 Array 共享原始 target
和 Symbol，各自唯一 Union 参数的两个成员都通过精确 AST Symbol、唯一声明
及 valueDeclaration 对应全部源码对象。成员按来源配对，没有 opaque、重复
或额外合成属性；7 个属性中 6 对 Type 原始引用相同，仅 filter 派生数组变化。

Inspector 不调用 getter 或额外 checker，原 13 项及新增 13 项假对象检查通过。
原 depth / expression / property 门保留，Union constituents 在 held 和 query
间累计最多 16 个，本次读取 4 个。唯一 Job 耗时 0.5993054 s、CPU 0.625 s、
峰值聚合 commit 150,216,704 B，exit 0，无 timeout 或残留；原 6 GiB /
flags 8704 保留。RSS 有 1 次读取失败，不能称完整峰值。执行独审 SHA-256 为
`a0f09e232e7121c30d29c14753650cf27ac1a2460f941f44485cb5ab0fdfeb16`。
该证据只支持实现有界的源码双射证明候选，不证明真实 cdp.js 上下文已通过，
也不支持一般 union 等价、形状合并或扩大语义位掩码。

`draft-16/` 为 Array 的单 Union 参数增加精确源码双射，保持原 Object / Array
谓词、缓存位、查询顺序、proof 字段和身份域。Union 两侧及所有子树累计读取
最多 16 个成员，先检查剩余额度再读取索引。191 项纯检查通过，原 146 项源码
及结果精确保留；原 8 个 toy 结果逐字节相同，原 7 个标准库候选结果相同，
新增第 8 个精确 Union 候选通过。实际 12 个生成文件也与 draft15 逐字节相同。

唯一完整运行因 `ERR_WORKER_OUT_OF_MEMORY` 失败：16.146818 s、
CPU 35.984375 s、Job 峰值聚合 commit 629,796,864 B，exit 1；
无 timeout、残留、RSS 读取失败或主动终止。Worker 未发送消息，因此没有
`real.result.json`，也没有成功 seal、最终索引或未落盘 work。
513 个运行绑定及全部 8,680 个快照文件前后相同。

123 片均已独立解码，闭合 103 个源码；source 104 的 `internal/gui/assets/app.js`
仅保存 `[0,2816)` 的 11 个范围。累计 6,886 个调用、3,064 个声明、904 个
callback units 和 356,276 条 Type 记录；raw 79,358,973 B、gzip 6,098,215 B、
proof 192,922 B。真实 cdp.js 节点在第 69 片通过：held:3091 / query:8、
3 对 fresh 对象、6 对稳定叶、7 个属性、1 对 Union、4 个 expression、深度 2。
原 68 片 raw / gzip 逐字节相同，三表 42,870 行 / 213 块保持原始基线。

最后保存的 heapUsed 为 532,329,988 B，不能据此确定 OOM 函数或完整容量。
保留的核心产物为 7,790,686 B，尚未触及原 32 MiB 物理预算；
完整类型、原 17 条诊断末门及第三阶段仍未验收。执行独审 SHA-256 为
`0e9124f9b63fd8d69b5ae416e1a9e2fedbf823077cc4a96a15ea3e535535e8cb`。

`draft-17/` 仅增加固定 4,096 B 的最后阶段记录，父进程创建后一次计入原
32 MiB 物理预算；记录不混入运行中的不可变输入。原始 Worker 错误与记录器
错误分别保留。30 项记录器纯检查、6 项错误优先级回放及 8 个原 toy 通过，
完整 toy payload 与 draft16 相同；移除观测后，4 份关键源码精确恢复原版。

唯一完整诊断仍因 `ERR_WORKER_OUT_OF_MEMORY` 失败，耗时 22.3426798 s、
CPU 45.359375 s，Job 峰值聚合 commit 640,716,800 B；没有 timeout、残留、
RSS 读取失败或主动终止。684 个运行绑定及全部 8,680 个快照文件前后相同。
没有 Worker 消息、完整 result 或成功 seal，所有原预算和验收门保持不变。

最后有效记录为 sequence 3,455、`capture-traversal/before`，source 104 的
app.js、`from=2816`，已写完 123 片。heapUsed 为 533,830,500 B，
heap_size_limit 为 562,036,736 B；这只定位最后观测边界，不确定崩溃指令、
GC 后存活量或 draft16 的原因。源码未建立跨范围 payload 的长期引用链；
后续仅尝试一次单范围函数返回紧凑索引行的生命周期候选，不据此宣称修复 OOM。
123 片 raw / gzip 与 draft16 逐字节相同，完整三表的 42,870 行 / 213 块通过
解码；核心产物连同记录共 7,834,127 B。审计器自身的原型比较和 expression
上限断言曾两次拒绝，原脚本及错误另存，按实际序列化边界和冻结 guard 的
64 节点上限修正后完成核验，没有修改 workload 或其失败记录。

`draft-18/` 仅将单范围采集、复核及写入抽为返回紧凑行的同步函数，
精确逆变换可恢复 draft17；其余 15 份副本保持。8 个 toy 的完整结果逐字节
相同，准备步骤有 1 次 RSS 读取失败，如实保留。唯一完整运行仍报
`ERR_WORKER_OUT_OF_MEMORY`：17.6631154 s、CPU 38.734375 s、Job 峰值
commit 639,094,784 B；无 timeout、残留、RSS 读取失败或主动终止。
847 个输入绑定及全部 8,680 个快照文件前后相同。

仍仅保存相同的 123 片，raw / gzip 与 draft17 逐字节相同，三表
42,870 行 / 213 块保持；含原生运行证据共 7,871,090 B。最后有效日志为
sequence 3,454、`write-range/after`、source 104 的 `[2560,2816)`，
work 等于物理第 123 片，但日志中的 completed_scopes 为 122。此观测位于
函数返回及外层账本更新之前，不能声称下一次 capture 已开始，也不能定位
具体 OOM 指令或持有对象。独审报告 SHA-256 为
`26a2144504a23786699e0f36fd9e37e2cfd5c00f47fda33781d0fbc66505d9ae`。
单函数边界没有推进保存前缀，停止继续排列作用域。后续先核实自然 GC 后的
存活堆趋势；当前绑定的 Node v22.23.4 ia32 的 Inspector sampling 读取会
强制 GC，故在原约束下不采用。完整第三阶段继续为 false。

`draft-19/` 保持原查询及 13 份 workload 模块不变，只增加 CLI 被动
`--trace-gc-nvp` 和同 Job 的输出采集进程。两个 256 KiB 环文件及固定
8 KiB 元数据共 532,480 B，从原 32 MiB 门中预扣一次。原 30 s / 6 GiB
Job 包含新增进程和管道开销；子 runner 的 28 / 29 s 计时起点保持原样。
源码逆变换、9 项采集检查和 8 个 toy 通过，整个 toy 结果与 draft18
逐字节相同。采集合成检查有 1 次 RSS 读取失败，其他本轮 Job 无此失败。

唯一完整诊断仍为 `ERR_WORKER_OUT_OF_MEMORY`：19.4100133 s、
CPU 38.984375 s、峰值 Job commit 656,568,320 B，无 timeout、残留或
主动终止。1,016 个输入绑定及 8,680 个快照文件前后不变。物理保存
120 片；最后有效日志为 sequence 3,373、`capture-held/before`、
source 104 的 `[2048,2304)`。trace 会改变调度、分配和 I/O 成本，不能把
此前 123 片与本次 120 片的差异归因为某个特定对象或优化退化。

采集正常结束，两个真实 EOF 均到达，无采集错误；原 child exit 1 独立保留。
stdout 观测 1,087,616 B，环覆盖早期 825,472 B，再剔除开头 412 B 的不完整行。
剩余 229 行均可解析，stderr 为空。一个 PID/isolate 的 14 次 major GC，
时间从 13,677 ms 至 17,062 ms，GC 后对象字节由 521,373,592 B 升至
529,630,100 B，其中 9 次上升、4 次下降。这支持持续存活堆压力，但没有
独立 Worker 映射，也不能据此认定 checker cache、具体 retainer 或排除瞬时峰值。
固定环限制的是保留和落盘字节，不能限制 V8 累计输出量。完整第三阶段仍为 false。

本次执行的独立纯数据审计通过：120 片 raw / gzip 与 draft18 的对应前缀
逐字节相同，完整三表的 42,870 行 / 213 块均可解码且字节保持。含 trace 和
原生运行证据共 8,182,436 B，未超过原 32 MiB 累计门；没有完整 result 或 seal。
执行独审 SHA-256 为
`edab029418a7a1277a276e15f170f9fd78027e2ea0d7b9b19223f8303cb3ac7d`，
GC 分析报告 SHA-256 为
`6fcf3a0925eb9dd2b811aba08e56e9c1674829d9d8b2579c084db092fa720d8f`。
未重跑 draft18 / draft19 的 workload。

随后沿实际导入链只读核查单范围容器、effect witness 和 TypeScript 5.9.3。
未找到已完成范围的 Type / Signature 映射进入累计索引的自有保留链。
Program、checker 和全程 Symbol witness 均为强根；TypeScript 也有类型及关系
缓存机制，但没有本次对象实例、独占所有权或 retained bytes 的归属证明。
`getTypeCount` 与 `getInstantiationCount` 是累计创建或工作计数；关系缓存
getter 只返回四张表的 size，不能直接解释存活堆。源码审查报告 SHA-256 为
`00e9effa29d97b0217eaf3e1b2c74c4152a538c4d92810ce274d0dbac933845c`。
停止猜测性调整 lexical lifetime；任何后续诊断先核对观测成本和可检验假设，
不放宽预算，也不把前缀一致解释为整仓验收。

`draft-20/` 回到 draft18 的原 runner，仅在四个既有范围边界读取公开编译器
计数，复用原 4,096 B 日志及写入位置；没有 GC trace 或新 supervisor。
14 份其余副本保持，改动的 scopes / runner 精确逆变换回原版。
6 组假 getter、2 项实际 observer 错误通道及 20 份语法检查通过；完整绑定的
1,517 条源路径在最大安全整数下，日志 payload 最大 2,512 B，小于 4,052 B。
源码生成、语法检查、错误通道检查分别记录 2 / 19 / 1 次 RSS 读取失败，
均保留原记录，没有重复执行。它们没有创建 Program。

准备步骤和原 8 个合成 Program 通过；整个 toy result 与 draft18 字节相同。
toy 用时 1.6598984 s、CPU 3 s、峰值 Job commit 1,723,568,128 B，
无 timeout、残留或 RSS 读取失败。实际 observer 只增加 44 个数字，加原
3 项为 47 项；保存累计计数和三段最大非负增量，不含对象图或 retained bytes。
采样上限为 1,024 次，第 1,025 次尝试才标记 cap；不会据此中止原负载。
源码独审 SHA-256 为
`eeb3b1b4a059b8466766594c4c9b5d40baaa789021022735245a54dc752db8bf`。
这些仅接受候选准备与小夹具，尚未构成真实容量或第三阶段验收。

该候选的唯一完整运行仍为 `ERR_WORKER_OUT_OF_MEMORY`：18.5563816 s、
CPU 43.09375 s、峰值 Job commit 640,507,904 B，exit 1；没有 timeout、
残留进程、主动终止或 Worker 消息。RSS 读取失败恰好 1 次，保留原记录，
没有通过重跑掩盖。1,066 项输入绑定及全部 8,680 个快照文件前后相同。

随后唯一执行的纯数据审计退出 0，完整核对 124 个物理片段。前 123 片的
raw / gzip 及归一化 proof 与 draft18 相同；新增第 124 片独立解码，
没有旧字节对照。完整源码为 103 个，source 104 的 app.js 保存到
`[2816,3072)`；三表的 42,870 行 / 213 块全部核验。核心产物共
8,019,556 B，包含原生运行证据后为 8,020,649 B，未超过原 32 MiB 门。

最后日志为 sequence 3,492、`held-views/before`、source 104 的
`[3072,3328)`，completed_scopes 为 124。计数器仅保存此前的
`capture-held/after` 第 498 次采样，未禁用或封顶；它早于最后日志，
不能当作 OOM 瞬间计数。相对 baseline，Type / Symbol / Instantiation
累计增加 63,103 / 221,836 / 156,263，四张 relation 表合计增加 731 条；
这些数值不能证明存活对象数、retained bytes 或具体持有容器。

执行独审 SHA-256 为
`e9efa362e7145023c7cfb8a2ca82d4c2abce13a17fea4d7ce046b0b490b96198`，
机器审计结果为
`98adccc6319b15a346ef721d6a00c7d03473b67ce93e88cf6d130888a8f27b73`。
证据完整性通过，真实 workload 仍失败，没有完整 result 或成功 seal。
下一步缺少实际对象到 GC roots 的保留图和独占占用证据；本轮停止同类
计数与生命周期试验。单次堆图诊断需事先另定观测及资源边界，不能追认成
原预算下的验收。决策报告 `draft-20/next-evidence-decision.md` 的 SHA-256 为
`ef4477d07fa57af78cfb2ca7cb5f0b82c650692dd18b9e44ca0cb4b0b369ab9e`。
完整 TS 类型、回调、生产 range/native、真实宿主及默认 x64 仍未验收；
FullStage3Accepted 继续为 false，未提交或推送。

2026-11-13 经用户授权，另做一次独立堆图诊断，目录为
`ts/retainer-capture-20261113/attempt-1/`。诊断边界为单次捕获 Job
120 秒 / 6 GiB commit、原 512 MiB Worker old-generation、接收原始流
2 GiB / 全部捕获产物 512 MiB；仅成功捕获后才允许一次独立离线分析。
这些诊断预算不替代原验收门，也不能证明观测不干扰 GC 或执行成本。

准备阶段的 helper / scopes 逆变换、固定运行时内置 JS 比对及 9 份语法检查
通过；离线分析器的 416 项合成断言和 121 个独立支配关系真值图也通过，
但这些检查没有覆盖 helper 运行时哈希清单的完整路径闭包。唯一真实 Job
在 3.2955597 秒退出 1，CPU 2.78125 秒，peak Job commit 123,707,392 B，
无超时、无残留进程，记录 2 次 RSS 读取失败；6 GiB Job 限制在启动前及
结束时均核验。没有重跑本次诊断或 draft18 / draft19 / draft20 workload。

直接失败原因是 `helper/main.mjs` 的 `helperInputs` 仍把 `../rich.mjs`
解析到新目录中不存在的文件，返回 `ENOENT`，在调用 `createProgram` 前
停止。检查点调用数为 0，日志仍为 sequence 0，没有堆图、范围或 effects
输出，未启动真实离线分析。原 `ENOENT` 消息保留在 helper outcome；
外层 `Checkpoint not captured: error` 的断言栈是后续错误，不能当作
原始 `ENOENT` 栈。运行期间 1,094 项输入绑定及 8,680 个源码文件前后
核验一致。准备清单 SHA-256 为
`448dce98cd1249599a97100aa2ca50978242bd2b53d70b08a73ca002b578bfa0`。

随后唯一执行的纯数据审计退出 0，结果为 `capture_failed`、
`evidence_passed=true`、`capture_passed=false`；当前 1,094 项输入及
8,680 个源码文件逐项复核通过。37 份已有文件连同本次审计结果共
1,477,641 B，未超过诊断的 512 MiB 总额。结果 SHA-256 为
`24d193e9b7d5cd6fa9874e492e7ec1640b282722691610133cc3be1116d2acc5`。
审阅期间曾误收短已绑定的 `source-review.md`，短版单独保留，原版已按准备
清单的长度和 SHA 精确恢复；这不等于期间从未改动。独立失败审阅
`capture-failure-review.md` 明确更正此前源审遗漏及恢复经过，SHA-256 为
`1f574ac1729bc7dc7865d41ab95ad7d9f6a1c4c838043937c0e41a4c291af416`。

本次失败说明诊断准备存在漏项，没有新增真实对象保留关系证据。下一步需要
先修正运行时哈希清单，使其指向实际消费的冻结模块，并补上不创建 Program
的路径闭包检查；本次单次授权不包含失败后的自动重试。完整第三阶段仍未通过，
不据此修改编译器缓存、对象身份或生产逻辑，也没有提交或推送。

2026-11-14 在独立的 `ts/retainer-capture-20261113/path-preflight/` 完成路径
修复和静态预检，未修改失败目录。只改 helper 哈希清单中的 8 个字符串：
5 项指向实际使用的 draft18，`type-encoder`、`type-witness` 和 `occurrences`
3 项指向实际使用的 draft9；将这 8 处逆变换后与失败版本字节完全相同。
scopes、capture 和 stream 副本保持原字节，未修改语义查询或遍历逻辑。

唯一执行的预检退出 0，使用固定 ia32 运行时和 TypeScript 5.9.3 的
`createSourceFile` 解析脚本，未导入目标 helper、创建 Program、Worker 或
Job。旧清单的 8 个缺失路径全部检出；修正后的 13 项哈希清单与递归发现的
13 个模块 / 14 条非内置 ESM 边对应，另外 3 项“存在但版本错误”的 draft18
同名文件反例均被拒绝。两处已知动态 URL 和唯一外部 `require(entry)` 单列，
其余未知形式拒绝；这不覆盖目标解析、DLL/preload 或 capture 入口的完整闭包。
新增 helper 的 Node 语法检查及只读源审均通过。

预检结果 SHA-256 为
`b65b1bba2e120d29da584f4cb8307eaaa8c88b6c145e5149e4b07e00ec682b9d`。
新准备清单绑定 1,099 项输入，写出前逐项核对长度及 SHA；自身由 capture
入口另行核验。清单 SHA-256 为
`fbfe174d380d0c115b635be76d10c327a5bce887d45611b6bba42d9c5f18cad7`。
预检结束时目录有 7 个文件合计 370,230 B，全部用于修正版和验证证据，未新增堆图。
准备清单明确记录 `execution_started=false` 和
`diagnostic_execution_authorized=false`；这些字段描述准备时的状态，当时尚未
启动第二次捕获或真实离线分析。静态路径通过不能证明原 TS 内存问题已经修复，
也不能代替同源码整仓对照、成本和恢复路径验收。

2026-11-14 用户另行明确允许按原诊断边界执行第二次单次捕获后，在
`path-preflight/` 唯一运行修正版，没有覆盖第一次失败证据。真实 Job
20.5425761 秒退出 1，CPU 39.796875 秒，peak Job commit 629,833,728 B，
peak sampled RSS 640,057,344 B；无超时、无残留进程、RSS 读取失败为 0。
6 GiB Job commit 限制在启动前及结束时均核验，Worker 仍限制为 512 MiB
old-generation，运行时、workload 和语义查询预算未变。

本次已经越过原路径错误，但 Worker 返回 `ERR_WORKER_OUT_OF_MEMORY`，
没有 Worker payload、堆图或检查点文件。最后完整日志为 sequence 3344，
`capture-held/before`，源码 104 的 `internal/gui/assets/app.js` 范围
`[1792, 2048)`，当时已完成 119 个 scope、103 个源码，heapUsed
530,910,756 B。检查点设在第 120 个 scope 完成后，本次未到该位置；
这只证明该检查点在这次运行中不可达，不能据此推断具体对象或 cache 的保留量。
1,100 项输入绑定和 8,680 个源码文件在运行前后均一致。

将原纯数据审计器逐字节复制到新目录，21 项自检通过，随后唯一审计退出 0：
`evidence_passed=true`、`capture_passed=false`。119 个完整 scope 的原始
内容、gzip 和归一化 proof 与冻结 draft18 一致，没有额外 scope 或不完整
proof 尾部；完整 effects 为 42,870 行 / 213 块，与基线一致并逐块解码验证。
审计时 139 份已有文件连同结果共 8,883,900 B，低于捕获总产物 512 MiB。
审计结果 SHA-256 为
`26e929d89af4df25d3c182b7a2e8f840d150c48fe9879f6a5b6275a093da1098`，
原始 execution SHA-256 为
`284c70fb5201df30eb05cb867264c07f5fb0e3e694c116a252769f818ce1139e`。
这里的纯数据审计不是堆图离线分析，没有创建 Program、Worker 或 Job。

按失败停止的授权边界，没有重试捕获、运行真实离线堆图分析或重跑冻结
draft18 / draft19 / draft20。两次捕获失败证据和本次完整前缀继续保留，
没有据此删除 checker 状态或修改对象身份；第三阶段仍未通过，未提交或推送。

随后只读审查检查点生命周期：现钩子位于 `collectRange` 返回和 scope
ledger 更新之后、源码游标终态检查和 `source_count++` 之前。源码 103
的最后一个 scope 是 112，当时记录 heapUsed 528,140,064 B，较 scope119
只少约 2 MB，不能证明有快照余量。全部 119 个瞬时样本的最低值来自
scope11，为 485,214,000 B；这也不是 GC 后 live bytes 或快照预算证明。
更早检查点的具体候选、不同边界的计数断言和限制已记录在
`retainer-capture-20261113/next-decision-20261114.md`。它仅是未获执行授权的
提案，没有创建第三次捕获目录、修改冻结脚本或启动新的 workload。

2026-11-14 用户随后明确授权所有捕获，在新目录 `checkpoint-11/` 准备并
独立审查了更早检查点。准备清单 SHA-256 为
`f85941e24fe79407c28e44795b49752698f76d1e5b6d5023ecca498b7775bcfa`，
1,109 个输入逐项核对；13 个 helper 模块 / 14 条导入边及逆变换检查通过，
纯审计器 21 项自检通过。scope、capture、preparation 和审计断言闭合：
proof / checkpoint 为 11，完整 proof source 为 11；helper outcome source
为 10，写入在 ledger 递增前的最后 journal scope 为 10。活动源码为
`lib.es2015.collection.d.ts`，范围 `[0,14)`、`last=true`。

这次唯一捕获实际到达 scope11，写出 checkpoint 后在 V8 原生堆图生成中
失败，stderr 原文为 `Out of memory: HashMap::Initialize`。Job 耗时
18.8925147 s、CPU 26.171875 s，peak commit 1,486,053,376 B，
exit `2147483651`（`0x80000003`）；无超时、无残留进程，RSS 读取失败
3 次照实保留，前后 Job commit 限额均验证。没有 heap、partial 或
`capture.execution.json`，因此没有正常退出后的 producer 复核证词。
纯数据审计另外重新核对全部当前输入及 8,680 文件快照，结果
evidence PASS / capture FAIL；11 个原始 / gzip / 归一化 proof 与冻结
draft18 相同，完整 effects 42,870 行 / 213 块相同。审计时连同结果共
32 个文件、3,122,998 B；结果 SHA-256 为
`fe4d9ab4176c37a026acac39204e6f080290ab8a4f57eab007db65a751822d5f`。
没有运行真实离线分析，也没有重跑冻结 draft18 / draft19 / draft20。

随后只读检查原 Node PE：machine `0x014c`、Characteristics `0x0102`，
未设置 Large Address Aware。独立诊断 `checkpoint-11-laa/` 仅在副本
offset 326 设置 `0x20`，其余字节不变、逆变换完全还原原件；原件
Authenticode 有效，修改副本为 HashMismatch，没有更改签名或系统策略。
副本 SHA-256 为
`9eafbc6ae057c294629564aee45374f6167d2589271409d06ff2ce9efc14f3c9`。
该诊断明确改变运行时地址空间，不能替代正式运行时或证明高地址兼容性。
Worker / Job / 超时限额保持原值；副本纳入产物计费，gzip 上限收紧为
374 MiB，加副本预留 74 MiB 和其余预留 64 MiB，共 512 MiB。
准备清单 SHA-256 为
`080796e48b27ae81420e5fb36db0ebc2ed63118b98f82ed103130ad7bb9f733a`，
1,118 个绑定经独审，捕获入口核对实际 execPath / SHA，helper 和 scopes
原字节未变。

LAA 诊断也到达同一检查点，但 29.6987053 s 后退出 `3221226505`
（`0xc0000409`），CPU 34.125 s、peak Job commit 3,723,247,616 B。
stderr 为空，原因未证明；不能仅据退出码或峰值认定 OOM。无超时或残留，
RSS 读取失败 6 次，Job 限额前后验证；无 heap、partial 或 execution，
不具备 producer 正常收尾复核。纯数据审计 evidence PASS / capture FAIL，
11 个 scope 原始 / gzip / 归一化 proof 及 effects 数据块仍与基线相同；
effects manifest 的路径归一化后相同，不声称整个目录逐字节相同。
审计时目录含结果共 79,947,337 B，结果 SHA-256 为
`28811c03628a76a6afb225e6f7a8747f9a242d00bccbef6eb83b95436e175fd0`。
两种完整堆图方案均失败后，停止重复这两种捕获；后续分配采样只提供
分配栈线索，不能替代保留路径、独占支配占用或第三阶段验收。

随后在独立的 `checkpoint-11-sampling/` 使用原版 ia32 Node 和同线程
Inspector 分配采样，间隔 32,768 B；请求不保留已被 major / minor GC 回收
的对象样本。scope11 同步读取 profile，返回前必须恰好一次回调，没有开放
Inspector server。采样读取会影响 GC 和运行成本，不是原预算下的验收。
12 项 sampler 和 21 项审计器自检通过，准备清单 SHA-256 为
`2fc70bb479d230c9fe1c8e265153ef590c399ed4b0d6944d94be78ea9aec0db2`。

首次采样到达检查点，但 JSON 超过私设 24 MiB 上限，以
`Sampling JSON exceeds private cap` 拒绝写出；没有 samples gzip，不是
OOM。Job 13.0372024 s、CPU 20.640625 s、peak commit 785,596,416 B，
parent exit 1、Worker exit 0，无超时、残留或 RSS 读取失败。
1,121 项输入（含 preparation）及 8,680 个源码文件在 producer 前后相同；
原错误记录中的 `message_error.message="undefined"` 保留。纯数据审计
evidence PASS / capture FAIL，11 个前缀和完整 effects 与冻结基线相同，
连结果共 3,161,876 B；审计 SHA-256 为
`e780e53d0656d747fc995eb602b28c95fd4b81e2031d0e823cef69f47ae11bff`。

唯一粗化修正在新目录 `checkpoint-11-sampling-256k/` 将采样间隔改为
262,144 B，没有扩大 24 MiB JSON 上限或其他预算。独立静态审查确认 helper、
scopes、capture、audit 和 writer 保持原字节；差异仅为采样间隔、对应自检
对象数及新增 preparation 脚本绑定。1,121 项输入和 preparation 已核验，
准备清单 SHA-256 为
`63491247ab297b83bf43b3c33b6efe021ec1dbb7bf714142ef991b7974f80c36`。

粗采样成功到达同一检查点并正常收尾：Job 11.495174 s、CPU 18.703125 s、
peak commit 602,980,352 B，parent / Worker exit 均为 0，无超时、残留或
RSS 读取失败，6 GiB Job 限额前后验证。producer 前后核验 1,122 项绑定及
8,680 个源码文件。采样 gzip 为 261,823 B，producer 记录原始 JSON 为
4,949,891 B，此时纯数据审计尚未独立解压核验；
gzip SHA-256 为
`15d28d5887e4cd2b0471707f6cd082537920c66df1d8825777cd50c95d7fc580`。
纯数据审计 evidence / capture 均 PASS，11 个 raw / gzip / 归一化 proof
与冻结 draft18 相同，完整 effects 42,870 行 / 213 块相同；连审计结果共
3,420,874 B。审计 SHA-256 为
`308777e76bb73a8f8feaafd798bfc50d7bbdfed8490445b2c167f2d105de6d2e`。
该成功仅允许离线分析采样，仍没有 retaining paths、独占占用或可删除对象
证明，完整第三阶段继续为 false。

离线分析使用单独的 x64 Node，仅解压和读取采样数据，不创建目标 Program
或 Worker。压缩 / 原始长度及 SHA 均已独立核验，解压上限仍为 24 MiB。
首轮 8 项自检及静态审查通过，分析 Job 0.5728498 s、peak commit
120,258,560 B、exit 0；结果 SHA-256 为
`377a4b43bd03f284d3611ea5b68f5471c10ca7a381333058bf423453f3de8b54`。
真实栈暴露分类器只匹配斜杠的问题，将 Windows 反斜杠的 TypeScript 路径
归入 `other`。该报告、源码、准备清单和运行证据全部保留，不覆盖为成功分类。

修正在独立的 `checkpoint-11-sampling-analysis-v2/` 进行，只在来源分类前
归一化斜杠，不改原始 frame、分配栈或采样数据。新增 Windows、斜杠及
file URL 等价检查后，11 项自检通过；准备清单绑定首轮全部 8 份文件、
原捕获和审计输入，共 1,160 项。准备清单 SHA-256 为
`9c44b017fef4bf0f2ede49629277735daa56216a7874cc54375a72162829a81d`。
修正版实际离线 Job 0.5548226 s、peak commit 107,106,304 B、exit 0，
结果 SHA-256 为
`b1a57dee26abbbfacc68d94e406ef87d10b3aa6dd64c41ff2c193da5849fa261`。
这两次均为数据分析，没有再次捕获；无超时、残留或 RSS 读取失败，120 秒 /
6 GiB Job 限额各自通过核验。

20,566 个分配栈节点、1,656 个样本的直接分配来源如下。`node.selfSize`
合计 456,389,972 B，`sample.size` 合计 456,390,044 B；两者都是缩放估计，
不能解释为精确存活量、原始采样对象字节或支配占用。采样读取可能触发 GC，
上游 Node v22.23.4 源码核查也不构成本机 exe 的完整构建来源证明。

| 直接分配来源 | 估计字节 | 占估计合计 |
| --- | ---: | ---: |
| TypeScript | 359,238,756 | 78.71% |
| Node 内部 | 53,421,300 | 11.71% |
| 未归属等其他帧 | 39,267,680 | 8.60% |
| 自有 helper | 4,462,236 | 0.98% |
| 诊断脚本 | 0 | 0.00% |

这不是根所有权分组：Node 的最大单栈为 Buffer 解码，来自 helper 的
`read -> host.readFile -> createProgram`；无 URL 的 Map 栈也可由 TypeScript
的 `createSymbolTable` 调用。实际源码中的读取路径将文本交给 SourceFile，
Program、checker 和 witness 仍是强根。helper 的直接分配占比不能作为其
独占保留量上限，更不能证明可删除 checker cache；本轮未据此改生产逻辑。

最终纯数据检查确认只有来源分组改变，其余 summary、原始 frame、分配栈、
压缩及 raw 绑定均与首轮相同。两份分析目录连同收尾脚本和结果共 18 份文件、
1,600,536 B，低于 32 MiB 总产物门；结果
`retainer-capture-20261113/sampling-final-check.result.json` 的 SHA-256 为
`0203f786888ec131f77aca68a0a2e6b95cf28463bffbb628483e5ed287816e70`。
此前同版本 x64 只测过 350 roots 子集，没有完整 Program 运行；旧 Node v26
x64 的完整输入失败不能当作 v22.23.4 的全量架构对照。普通 ia32 的原生分配 OOM、
LAA 原因未明的异常退出分别保留，不统称为已证明的地址空间限制。
另以 LAA 指标最后写入时刻（2026-11-14 11:09:19.8609831，UTC+08:00）
前后各 3 分钟查询 Application 事件 1000 / 1001。沙箱原错为
`Attempted to perform an unauthorized operation.`；提权只读查询后返回
“找不到与指定的选择条件匹配的事件”。此结果没有取得新的崩溃原因证据。
当前仍缺少 retaining paths 和可删除容器证明，第三阶段继续为 false，
未提交或推送。

随后精确清理 `checkpoint-11-laa/node-x86.exe`，释放 76,824,392 B。
原版与副本的完整 SHA、长度和唯一字节差已验证：offset 326 从 `0x02`
变为 `0x22`；保留原版与正反变换记录即可恢复同路径、同 SHA 的副本，
没有另存一份程序归档。删除前检查规范路径、祖先重解析点、415 个进程和
独占读写访问，实际仅删除该文件。334 份捕获及分析文件共 24,790,770 B，
执行前后完整清单、长度与 SHA 均相同，独立后置核对通过。
`laa-cleanup/execution.result.json` 的 SHA-256 为
`6f7bd199d877850ebaab91b995573733c95cbb07ed982d0ebaddc93997f102ba`。
原失败结果保留；重跑绑定该副本的历史 LAA 审计前，须按
`laa-cleanup/cleanup.ps1` 的 Restore 模式精确恢复并核对。

新机制先在 `debug-track-capability/` 做一次纯合成能力探针，不加载 TS。
原版 ia32 Node 使用 `--allow-natives-syntax --track-retaining-path --expose-gc`，
Worker 仍为 512 MiB；两个全局 holder 保留目标，第三个目标仅弱注册，
跨事件循环后显式 GC 一次。原生 stdout / stderr 各限 1 MiB，先保留剩余
额度再请求终止。Job 实际 0.2940153 s、峰值 commit 41,664,512 B，
child exit 0，无 timeout 或残留进程；RSS 采样有 1 次读取失败。
stdout 为 149,753 B，stderr 为空；Worker 报告弱目标已回收，并输出两条
存活对象到 Global handles 的实际路径。

原 wrapper 因要求地址带 `0x`，未识别 Windows `%p` 输出的裸大写十六进制，
最终 exit 1。原脚本、9 份产物及失败状态冻结，不重跑。独立目录
`debug-track-capability-review/` 按完整 stdout SHA、目标自身属性、
header / 首对象地址一致性、连续距离及具名 root 离线复核，通过 18 组纯数据
自检后实际 exit 0。原 9 文件共 176,967 B，完整摘要前后相同。
离线 Job 为 0.1740982 s、峰值 commit 41,590,784 B，无 timeout 或残留，
RSS 采样有 2 次读取失败；报告 SHA-256 为
`e1c67147b31c94681251f1c21d23bf84a1827948cf02744a0e4a15a48fa1d5cd`。
原 execution 的字节汇总为 null，由本次逐文件实数汇总纠正；原
`kill_requested=true` 出现在 child close 后的错误处理，不证明实际杀死进程。
此结果只接受该运行时的合成能力观测，不改写原 wrapper 的失败结论。
DebugTrack 仍需要全局首保留者表，且会关闭并行及并发 marking；它不是按
目标数有界的逆向查询，也不证明完整 Program 容量、支配关系或独占保留字节。

随后 `marker-capability/` 在相同 ia32 Node、flags 和 512 MiB Worker
拓扑下验证 `%GlobalPrint` 的原生输出边界，不加载 TS、不注册目标、不显式 GC。
输出严格为 native BEGIN、JS write、native END 和 Worker result，
stdout 553 B、stderr 为空。Job exit 0、0.2808353 s、峰值 commit
39,555,072 B，无 timeout 或残留，RSS 采样读取失败 1 次；
6 GiB / flags 8704 在启动前及结束时均核验。原输入绑定保持不变，
独立只读审查通过。准备记录 SHA-256 为
`19aa12ac0a75b3611d473ac296cf1fab813831380ea71608487fdd92297e6d8f`，
执行记录 SHA-256 为
`2346019e7c0d66696f5f236a508008c11530fa0c8ba10470da90eb5cf835437d`。
此结果仅支持下一轮采用同拓扑的输出标记；真实 GC retaining dump 仍须
逐段验收，不能据此宣称已取得真实 TS 保留路径或容量修复。

真实 `checkpoint-112-debug-track/` 已做一次捕获。原 helper/scopes 仅有
3 处诊断 hook，逆变换恢复原文精确相等；1,248 项绑定、112 个参考片段及
完整 effects 已封存，27 项纯数据自检通过并经独审。计划在 scope 111
弱注册 `scrollends.js::paint` 的实际 Type，在 scope 112 原检查点显式 GC
一次，不新增 checker 查询或持有该对象的引用。

实际 Job 在任何 scope、Worker 结果或检查点落盘前失败，不能声称已建成
Program 或执行注册、GC。stdout 为零，stderr 203 B，原生 fatal 为
`concurrent_marking_handle_ implies !concurrent_marking_handle_->IsValid()`；
child exit 2,147,483,651，outer exit 1。耗时 0.7676727 s，峰值 commit
140,673,024 B，无 timeout、残留或 RSS 读取失败，6 GiB 限额两端均核验。
此为运行时断言失败，不判为 OOM；原输入和失败现场冻结，不自动重跑。

冻结离线核验 exit 0，`evidence_passed=true`、`capture_passed=false`；
报告 SHA-256 为
`53359f0e789d7a1a1a35bcc60de711e2885bcb6ef511f083d524d103c992d0d8`。
该脚本因缺少 Worker 记录提前跳过快照内容检查。独立补验完整枚举并复算
8,680 个文件、143,926,547 B，成员、长度及 SHA 全部相同；1,248 项输入
及全部 15 份证据文件的绑定也保持相同，共 784,080 B。
原 parser 另有忽略额外畸形候选行的已复现限制；本轮没有路径输出，
后续实际路径验收必须独立补查全部候选行，不能仅依赖原 parser 的通过结果。

`cppheap-concurrency-synthetic-20261114/` 另做两组串行合成观测。
原 flags 下 JS concurrent/parallel marking 实值均为 false，而 CppHeap
concurrent marking 为 true；仅追加 `--no-cppheap-concurrent-marking`
后后者为 false。两 child 均 exit 0、无 stderr，未复现原 fatal。
Job 为 0.8381291 s、峰值 commit 92,766,208 B，无 timeout 或残留，
RSS 读取失败 2 次，6 GiB 限额两端均核验。未加载 TS、注册目标或显式 GC。
V8 打印 flags 时将两组首条 main-entry 与原生输出拼接，原 parser 因
要求行首而漏计，保留的 result 将两组 workload_completed 判为 false；
原输出和结论冻结。另行离线检查按真实 stdout 字节分片，逐组核对 8 条
phase 和 3 条 marker，17 项纯数据自检通过；10 份原文件和 21 个准备输入
绑定均相同。离线报告 SHA-256 为
`587862191f5c8000b9966386fe25757a2e646638a15c4da92b9dd1fb0d67b1a2`。
该观测确认两组合成工作完成及开关差异，不能证明崩溃因果、真实保留路径
或完整第三阶段验收。

随后单次 `checkpoint-112-debug-track-cppheap-off/` 已执行并冻结。
1,275 项绑定保留原全部输入，helper/scopes 与上一轮逐字节相等，仅追加独立
CppHeap 开关、同 flags 的 marker 副本，并收紧所有原生路径候选的解析。
59 项路径解析及 4 项成员自检通过。实际微型 Worker 和三个标记通过，
没有再次出现原 native fatal；完整分析返回 `budget_exceeded`，未注册目标、
执行 GC 或产生 scope 片段，journal 最后为 `capture-effects/before`。
这不证明原崩溃因果已修复，也不是 OOM。原 28 s workload 门保留；
Job 为 30.7139289 s、峰值 commit 1,089,363,968 B、exit 1，无 timeout
或残留，RSS 读取失败 1 次。所有输入及完整 8,680 文件快照前后相同。
离线检查独立枚举磁盘成员，不依赖 Worker 是否成功；证据通过、捕获失败，
报告 SHA-256 为
`f8c0938b9e594bddb86a76e2da2a602c1e7da56f38524582f8cf783a257cb623`。

经独审后单次执行 `checkpoint-112-debug-track-cppheap-off-100s/`，仅将内部
协作预算改为 100 s；正式 28/29/30 s 门及 512 MiB Worker、105/115/120 s
外门保持。1,294 个绑定保留全部旧输入及 28 s 失败的 19 个物理文件，
helper/scopes/marker 原字节不变，查询顺序、次数、深度和对象身份不变。
该诊断在 38.1029803 s 异常退出，Job 峰值 commit 1,173,917,696 B，
outer exit 1、child exit 3,221,226,505（`0xc0000409`），无 timeout 或残留；
RSS 读取失败 2 次。stdout 仅 96 B 微型标记、stderr 为空，没有 Worker 结果、
scope、目标或检查点，journal 仍为 sequence 3、`capture-effects/before`。
现有证据不足以确定 fast-fail 原因，不能判为 OOM 或 CppHeap 修复。
现场冻结，不自动重试。离线检查 exit 0、证据通过、捕获失败，独立枚举完整
快照并核对全部输入；报告为 629,742 B，SHA-256 为
`2018285f8f78deb9ffae14c64163f1a9ed8db43f69d65ebdae520b75fc4a08b6`。
这没有取得真实保留路径，也不替代正式容量或第三阶段验收。

随后使用私有 import-free ia32 `__fastfail(7)` helper 验证 GDB 观测链。
`fastfail-gdb-synthetic-20261114/` 仅准备，未运行 Job；路径分隔符别名和
重复模块问题修复在新 v2，旧现场保留。v2 在 GDB 启动前被输入绑定拒绝：
ia32 Node 读取 System32 发生 WOW64 重定向，实读 SysWOW64 文件；同时发现
PowerShell 对 ordered dictionary 的 `Measure-Object` 总量为 null，
实际 3,530,614 B 被记为 0。原生 x64 Node 离线核验明确拒绝该错误总量，
报告 SHA-256 为
`343574b4bdafda1df022dc86235a12faeee99b3ed4856ac16d2286a869b44159`。
v3 改为固定 SHA 的本机 x64 观察器，并显式累加 Int64 字节数；实际 helper
和未来 Program 仍为 ia32。v3 在 inferior 启动前拒绝晚加载的 UTF-8 BOM
编码模块，v4 通过共享 JSON 读取覆盖该路径。各轮失败均冻结，未覆盖重跑。

v4 的 1,944 项输入准备经独审，但实际 Job 仍失败：2.7919338 s、
峰值 commit 277,311,488 B，exit 1，无 timeout 或残留。GDB 捕到预期
`0xc0000409`、参数 7、线程栈及退出，结束核验又拒绝实际模块枚举触发的
`ctypes._layout`。其离线“证据通过、捕获失败”仅表示失败材料自洽，
原检查器因完整标记不足跳过了部分 STOP 的模块校验。新增独审发现 11 条
模块记录中 4 条将实际 SysWOW64 映像关联到了 System32 文件，PE
Machine / SizeOfImage 与 GDB 的精确加载基址矛盾；另外 7 条仅静态一致。
低地址 wow64cpu 实为 x64，不能按地址或文件名改写。SysWOW64/apphelp
还未进入原绑定。报告
`fastfail-gdb-synthetic-20261114-v4-module-review-1/report.json` 的 SHA-256 为
`f851efc585b4991bd41566a657d072bc2f8da47049a5b91872b4872492648380`。
全部历史记录均不构成加载映像字节哈希证明，也未进入真实 Program 捕获。

v5 在启动 inferior 或 Job 前的静态 readiness 被拒，现场保留：原
32,768 WCHAR `GetLogicalDriveStringsW` 缓冲实际返回 25，但内容全零。
另一个只读探针确认沙箱内 `QueryDosDeviceW` 返回拒绝访问 5，提权后
C / D / E 三盘映射正确。独立容量对照中 128 / 256 / 32,767 WCHAR
均返回 6 个完整盘符、长度 24，32,768 WCHAR 仍返回全零；探针报告
`fastfail-gdb-synthetic-20261114-v5-path-review-4/report.json` SHA-256 为
`3642dc07330d662132acbd117ac7525d0096f32f19c895b10db3562c3402bffc`。
这仅确认当前 API 行为，不推断内部实现原因。v6 仅将该缓冲改为足以容纳
全部 26 个盘符的 128 WCHAR，并拒绝不完整、空或重复 MULTI_SZ。
其共享自身进程 readiness 已实际核验 50 个映射模块的 NT 路径及内存 /
磁盘 PE 头，连续两份运行时快照相同。1,948 个输入、424 个 PE 和
12,616 条导入记录经独审；准备 SHA-256 为
`41adf832ce9a1e792c18bdbbbce3696df73bb5c955b02a9742c275018befb1d3`。
单次 Job 2.6001543 s、峰值 commit 322,383,872 B、exit 0，无 timeout
或残留，RSS 读取失败 4 次。停止点为 helper RVA 4,104，异常参数 7；
11 条模块的完整 NT 映射、内存与磁盘 PE Machine / OptionalMagic /
SizeOfImage 一致。实际 SysWOW64/apphelp、kernel32、kernelbase、低地址
ntdll 与 x64 wow64cpu 均正确归属。持有的进程句柄在继续前为 STILL_ACTIVE，
退出后 signaled，`GetExitCodeProcess` 得到 `0xc0000409`，与 GDB 相符。
固定 SHA 的 x64 离线检查接受捕获、证据及原生异常 / 退出三门，报告
522,417 B，SHA-256 为
`88395835b6cce42e824111690bae232f35f52a51450d1f4c65bea0918e85e24e`。
PE 头一致不证明整个加载映像逐字节相同；合成成功也不证明真实 Program、
故障原因或完整第三阶段通过。

执行后的独立复核接受全部 11 条模块记录：通过当前文件句柄取得的完整
NT 路径与捕获映射相同，独立磁盘 PE、长度和 SHA 与绑定一致，模块基址、
跨度及入口也一致；210 个运行时文件和现场清单通过，原目录前后未变。
报告 `fastfail-gdb-synthetic-20261114-v6-module-review-1/report.json` 为
35,133 B，SHA-256 为
`be3836fdc2b78f8615832fd73a4266667115f660825d61b2dcff61f7cc3cb5c8`。

真实 `fastfail-gdb-program-20261114-v2/` 保留全部 1,294 个原生输入，
仅增加 5 份逐字节相同的私有 workload 副本，native 输入共 1,299 个；
观察器的 2,183 个绑定独立存放。完整 8,680 文件快照、582 个 PE 和
19,301 条导入记录经独审，原五个 flags 和全部预算与冻结现场相同。
准备 SHA-256 为
`3a1811237bb3e179c394347a0c76656974631b23d600e6778c9de71cc9d41717`。
单次实际捕获失败并冻结：Job 117.3210771 s、CPU 118.53125 s、
峰值 commit 362,094,592 B、exit 1，外层 Job 未超时且无残留；
relay 达到 115 s 父期限并终止 GDB。原始输出只有 readiness、BEFORE 和
三个微型标记，没有 STOP、真实异常参数或原生退出证据。journal 仅为
sequence 1 `complete-program/before`、1,459 roots；它紧邻
`ts.createProgram` 前，后置记录未存活。现有证据不能区分低速初始化、
调试器影响或其他停滞，也不能按进程归因总 CPU。缺少 Worker 结果不证明
其父计时器未触发。固定 SHA 的离线核验接受失败证据与完整输入 / 快照，
observer 和原生异常 / 退出门均为 false，报告 836,057 B，SHA-256 为
`a8189fa97a49600569e9174ca17ab53c311cd5a45bcdef157649cccd98d297fa`。
下一次环境诊断在新 sibling 中单独显式设置 inferior 的
`_NO_DEBUG_HEAP=1`；不扩大预算、缩减 roots 或覆盖本次现场。

`fastfail-gdb-program-20261115-v3/` 已完成该次单独环境探测。8 份源码独审
通过；实际准备的 2,263 个 observer 绑定由主代理独立重哈希，native 仍为
1,299 个输入，5 份工作负载副本逐字节相同。原 preparation 中未覆盖的字段、
全部 flags 和预算相等。准备文件 809,435 B，SHA-256 为
`be35437439eab37d6d861d9cc31a062fef6acee48ad853b8064b100311d60404`。
静态 readiness 通过，含 50 个自身模块和连续一致的 runtime snapshot；
环境、策略、传输及 PE 纯自检全部通过。独立子代理的实际准备物审计因服务
503 未完成，没有将其记作独审通过。

单次 Job 77.8664282 s、CPU 80.46875 s、峰值 commit 1,235,111,936 B、
exit 1，未超时且无残留。原始 stdout 在 readiness 与 BEFORE 前恰有一行
`_NO_DEBUG_HEAP = 1`；journal 推进至 sequence 3 `capture-effects/before`，
当时 heapUsed 429,392,504 B。GDB 停在 `0xe06d7363`，观察器按原严格策略
拒绝，没有 STOP 或原生退出证明。固定源码 SHA 的离线核验 exit 0、
evidence=true，observer 与原生异常 / 退出门仍为 false；报告 876,255 B，
SHA-256 为
`805fdc958e0dd2de5e799abb658dc8b80e9e7835552a3a19bad25079ba12ee86`。
这不证明 heap 状态、变量的因果作用或原 fast-fail 原因。下一次只在新
sibling 中有界保存该中间异常的线程栈，再等待原 `0xc0000409`，预算不变。

`fastfail-gdb-program-20261115-v4/` 已完成一次有界中间停止捕获并冻结。
最终成功门仍要求原 `0xc0000409`、唯一 GDB exit、held Win32 exit 和
runtime AFTER，最多三个 `0xe06d7363` 中间停止使用独立记录。策略 28 项、
传输 5 项、PE 5 项、环境 12 项及 GDB 静态停止策略 8 项纯自检通过。
从冻结 v3 的 loader 日志发现 35 条唯一路径，新增静态绑定不代替实际 NT
映射验证。准备为 815,104 B，SHA-256 为
`9bcea0e375e4ef4aad1b44acbbb0f61eee0c1e0709cd36d6a320c9f353578c3f`；
主代理重哈希 2,279 项 observer 绑定、1,299 项 native 成员和五份逐字节相同
的副本，原字段、flags 及预算相等。独立源码审查只收到部分结论，未记为完整独审。

Job 为 37.1742855 s、CPU 40.25 s、峰值 commit 1,229,303,808 B、exit 1，
无 timeout 或残留，RSS 读取失败 1 次。保存一次 `0xe06d7363` 中间停止，
参数为 `[429065504, 267901952, 90603284]`，选中线程 13，异常地址属于
实际 SysWOW64 KernelBase，RVA 1,489,636。栈含 RaiseException，但后续符号
和回溯不完整，不能按最近导出符号推断根因。普通 continue 后 GDB 记录
EXIT_PROCESS 状态 -529,697,949，即该异常码；没有最终 fast-fail 停止，
也未在该意外退出路径保存 held Win32 exit，不能用 GDB 状态代替原生退出证明。

journal 最后为 sequence 3 `capture-effects/before`，heapUsed
431,667,440 B；Worker 结果、检查点和 native-child 后置证明均未存活。
离线核验 exit 0、evidence=true，observer 与原生异常 / 退出门均为 false，
中间记录的模块身份独立核验通过。报告为 883,439 B，SHA-256 为
`b5826031b5460a8893da422b7af3b6c39d256cacfa653e67e2064060091722a8`。
原 fast-fail 原因、OOM、调试器非干扰及完整第三阶段仍未证明；下一次仅在新
sibling 补充有界异常元数据与意外退出的 held Win32 证据。

`fastfail-gdb-program-20261115-v5/` 的源码及实际准备物分别通过独立审查。
准备为 819,647 B，SHA-256 为
`7610677cc4012fa8bb6ba3b272fdaee6250967318e2afde815d5fdc2fc0d80d2`。
全部 2,287 项 observer 绑定、1,299 项 native 成员、五份逐字节相同副本、
589 条 PE 和 19,550 条导入记录核对通过。原配置、flags、输入与预算保持；
JavaScript 策略 42 项及 GDB 停止策略 8 项、假内存 13 项、假句柄 12 项
纯自检通过，未用这些自检代替实际运行。

唯一 Job 为 37.935063 s、CPU 41.640625 s、峰值 commit 1,220,980,736 B、
exit 1，无 timeout 或残留，RSS 读取失败 3 次。一次 `0xe06d7363` 停止的
三个参数为 `[429065504, 263710048, 90603284]`。只读元数据假设沿
`[12, 4, 4]` 三个指针偏移读取四块共 288 B，每块完整位于已验证的
ia32 Node 映像内；末块偏移 8 的首个 NUL 终止字符串为
`.?AVbad_alloc@std@@`。这为本次调试运行的分配异常提供线索，不证明原始
`0xc0000409` 根因，也不区分申请大小、地址空间、碎片或其他分配限制。

普通 continue 后，在关闭原 held 句柄前，实际 `GetExitCodeProcess` 得到
3,765,269,347，即 `0xe06d7363`；句柄已 signaled，PID 与停止线程一致，
唯一 GDB exit event 和 `$_exitcode` 相同。独立诊断前缀保留该退出及无存活
inferior 的 runtime AFTER，原最终 `0xc0000409` 成功门未放宽。
journal 仍为 sequence 3 `capture-effects/before`，heapUsed
428,594,192 B，未生成 Worker 结果或检查点。固定源码 SHA 的离线核验
evidence=true，observer 及原生 fast-fail / 退出门均为 false；报告
925,830 B，SHA-256 为
`d439426858d89987577a729fed600af99b349e2b8a4c0f19885c7e46cb8540fd`。

实际现场独立复核通过全部 2,287 个输入、79 个执行产物和 80 个现场文件，
210 个 AFTER runtime 文件全部已绑定。按磁盘 PE section / RVA 独立读取
末块类型名相同；preferred base 4,194,304、mapped base 15,335,424，
三次盘上指针加 ASLR 偏移 11,141,120 后均等于捕获的下一块地址。
该结果只接受本次诊断证据；本轮冻结，不据此修改生产内存门或宣告完整第三阶段通过。

随后改用同版本 v22.23.4 x64，保留完整 1,459 roots、原 diagnostics、
查询顺序和 scope 11。`checkpoint-11-x64-headroom-20261115/` 仅将诊断
CLI 与 Worker old-generation 同时设为 2,048 MiB；正式 512 MiB / 28 s /
32 MiB 门没有改变。helper 与 scopes 和原 checkpoint-11 逐字节相同；
固定 exe 为 87,034,184 B，SHA-256 为
`dccc52de28d8df2ee22d2062424f8c563070d95d8ad70c54c4bf01d590dec14f`。

唯一捕获正常退出，44.2924572 s、CPU 50.046875 s，无 timeout 或残留。
实际 Worker heap limit 为 2,197,815,296 B，scope 11 heapUsed 为
972,135,192 B。完整堆图 gzip 为 197,455,453 B，解压为 1,183,072,132 B；
全部本目录产物含检查结果共 287,846,732 B，低于诊断 512 MiB 产物门。
但聚合 Job 峰值为 6,442,655,744 B，比原 6 GiB 门高 204,800 B，且记录
TotalProcesses=2。因此原 checker exit 1，evidence=false、capture=false；
不能以 producer 成功或文件完整改判通过。失败现场冻结，不放宽门、不重采。
原检查结果 SHA-256 为
`60345c0bf58fb0fa64a00f852ddf4871b241fe63ac86b0f8f5f1bf75b402f5b9`。

新 sibling `checkpoint-11-x64-integrity-20261115/` 独立核对 1,127 个准备输入、
1,154 个唯一绑定、44 个捕获文件及 8,680 个源码快照，前后均相同；流式 gunzip
的 CRC、raw 长度和 SHA 与 producer 相等。唯一纯数据 Job 为 16.7172941 s、
峰值 commit 116,736,000 B，正常退出、无 timeout 或残留，两端 6 GiB / flags
8704 均验证。该 Job 同样记录进程数 2，来源尚未确定。完整性报告 SHA-256 为
`2f8b2988fdb36055fd97ac53984b17b53e537fdcb38e6230fe4ff6ac7d1332c7`。
它只准许使用已有文件分析失败预算现场，不验收正式容量，也没有解析对象图。

离线分析 `checkpoint-11-x64-analysis-20261115/` 的首次执行 session 失去句柄；
检查时原 Node 与宿主进程均不存在，只留下两份零字节输出，没有 report、
metrics 或退出码。该目录冻结，结果记为未取回，不归因为超时或 OOM。
新 sibling `checkpoint-11-x64-analysis-20261115-v2/` 复用同一 gzip、固定
运行时及原流式分析器，增加宿主 PID、进程开始时间及 driver SHA 的启动记录。
20 项准备绑定和新 driver 均经独审；120 s / 6 GiB / 4,096 MiB old-generation /
32 MiB 本目录产物门不变，没有重捕获或覆盖原目录。

真实分析器正常退出，56.6308554 s、CPU 55.546875 s，峰值 Job commit
1,868,455,936 B，无 timeout 或残留，两端 6 GiB / flags 8704 均验证。
它完整解析 9,283,701 个节点、55,923,281 条边及 311,132 个字符串索引；
报告为 2,920,335 B，SHA-256 为
`98e972fd6c1b1df1988b20a2aa343cd596cc5ef9a0eeec49fd7d3c99bd39e7cf`。
原 driver 随后在 finally 的 `Measure-Object -Property bytes` 读取 ordered
dictionary 时失败，exit 1，未写出 execution 汇总；原脚本及错误不改判。
独立后置核验当前 20 项绑定两遍相同、raw/gzip 身份及报告 SHA 全等，
6 份本目录文件共 2,928,963 B，宿主和 Node 均不存在；报告
`checkpoint-11-x64-analysis-review-20261115/postverify.json` 的 SHA-256 为
`65b07281468557da9bf55bd3f1e04a87d7f01864dcb1fcdfc008021e83ff28f7`。
当前复核不能补作当时未持久化的后置绑定通过记录。

模型中全部 self-size 为 881,117,753 B，Stack roots 支配的子树为
844,516,788 B。checker Context 的模型子树为 58,569,752 B，
effectsWitness 为 653,304 B；Program、checker 与 AST 有多重强根，
这些数值不能推出删除任一缓存后的实际回收量。10 条条件 ephemeron 边仍按
OR 图近似；反向遍历累计达到 3,000,000 条访问上限，仅第一个目标的祖先遍历
完整，边详情仍截断，其余七个目标遍历不完整。没有物理排他或自动删除证明，
也没有正式容量验收。下一步先统计实际对象表示成本，再选择可检验的表示修复，
不重复已排除的 parent、默认字段或纯输出流式化候选。

随后离线 `checkpoint-11-x64-census-20261115-v2/` 复用已有流式 parser，
不重算支配树。它先持久化完整 13,278 组 type/name 直方图，再保存四个锚点
的出边统计及有界样本；总数精确为 9,283,701 个节点、881,117,753 B self-size。
Job 正常退出，耗时 31.3234862 s，峰值 commit 1,227,845,632 B，
无 timeout、活动进程归零。18 项自检通过，10 份产物共 1,673,717 B，
原 120 s / 6 GiB / 32 MiB 诊断门未放宽。首次逐边输出超限的 census 继续冻结。

只按 `type=object` 统计五个 AST 名称，得到 3,068,523 个对象、
436,330,872 B，占全部 self-size 的 49.52%；其中 Node 为 298,898,264 B，
Identifier 为 118,691,520 B，Token 为 18,461,960 B，SourceFile 为
279,128 B，没有 PrivateIdentifier 对象。同名 closure 不计入该口径。
这些仍是名称匹配和 self-size，不能当作可删除或排他保留容量。
checker Context 的 2,205 条 context/property 边只落盘 128 组样本，
明确省略 2,077 组；incoming 共保留 3,000 组，后三个锚点样本被截断。
独立 `checkpoint-11-x64-census-review-20261115/postverify.json`
核对当前 20 个输入绑定、直方图逐型聚合及所有截断合计通过，SHA-256 为
`79c623e9e394d426ff26f3bd7cce162596c4dd491c8f9f1673b55684b356a4eb`。
当前哈希仅佐证已持久化的前后记录，原捕获超预算仍不改判。

基于该统计停止仅外置数字标量的路径。在私有 `parsed-arena-20261115/`
原型中，仅重建默认 host 返回前的最终解析树，SourceFile 和真正的 NodeArray
身份保留，综合迁移 JSDoc、module indicator 和诊断中的可达引用；
合成节点继续使用 stock，内部 generic clone 与 `assertNever` 作窄补。
强 registry 绑定于独占的 compiler 实例，不能宣称公开反射或普通 GC 等价。
71 项对照涵盖 8 类完整解析图、10 条 clone、redirect、signed/NaN 字段、
真实 ES5 及两份 decorator 声明的诊断、29 个类型和 3 个签名观察，
全部一致。小 Job 耗时 0.757063 s，峰值 commit 174,149,632 B，
512 MiB old-generation 和 6 GiB Job 门保留，未接入生产。

`parsed-arena-memory-20261115/` 随后对三个最大源码串行运行 stock 与原型，
两侧 388,612 个语法节点及字段指纹完全相同。强制 GC 仅用于本次驻留诊断，
不能替代真实 Worker 容量门。stock / 原型的 retained heap 分别为
75,649,000 / 53,887,224 B，但 external 为 551,378 / 52,804,050 B，
heap 加 external 从 76,200,378 增至 106,691,274 B；ArrayBuffer 已包含在
external 中，不能重复相加。解析加转换耗时从 327.2073 增至 1,133.8078 ms，
Job 峰值 commit 从 165,920,768 增至 239,337,472 B，均正常退出无残留。
因此第一版表示的收益门失败，证据冻结，不启动完整 Program。
下一版仅检验更紧凑的带标签字段和移除值去重表能否消除已测存储开销，
失败则停止该路线；完整第三阶段继续为 false。

私有 `parsed-arena-v2-20261115/` 将字段改为 32 位带标签编码，去掉值去重
Map，并让后续 symbol、flow 和 cache 写入普通 own shadow。90 项小检查
通过，含 19 项新增数字边界；小 Job 耗时 0.7600931 s，峰值 commit
169,902,080 B，正常退出、无 timeout 或残留。行、值和 backing store 分别
限 4,000,000、2,000,000 和 768 MiB，强 registry 及公开反射限制仍保留。

`parsed-arena-v2-memory-20261115/` 复用已绑定的 stock 测量，只运行一次
候选。三个最大源码的 388,612 个节点及字段指纹与 stock 完全相同；驻留 heap
44,714,440 B、external 24,638,930 B，合计 69,353,370 B，相对 stock
减少 6,847,008 B，约 9.0%。解析加压缩为 1,043.4242 ms，约为 stock 的
3.19 倍。arena 有 388,609 行、232,485 个池值，backing store 24,087,552 B。
该诊断 Job 耗时 2.7807448 s，峰值 commit 189,464,576 B，正常退出、
无 timeout 或残留；强制 GC 仍只用于驻留诊断。它不能证明完整查询的容量、
时限或语义门，是否进行一次原门槛的完整私有运行待独立审计判断。

独立核验小检查和内存实验的输入、产物及复用 stock 结果通过，建议恰好一次
原门槛的完整私有尝试；报告 `checkpoint-11-x64-compact-review-20261115/`
下 `v2-memory-postverify.json` 的 SHA-256 为
`9319160a40cfd2192da4c984996cda2b9bea65255d4b758026cb5e9048e180ec`。
第一次完整静态接入发现 rich 身份校验器强制要求 AST 物理 own data，
与 arena 原型字段不兼容；该准备目录冻结，没有启动完整 Job。

另在 `parsed-arena-v2-full-bridge-20261115/` 补私有 logical-own-data 桥，
只接受精确 registry 节点、受控原型及未被替换的字段 getter/setter，并直接
读取已有 slab；普通 own accessor、Proxy、复制 slot、继承实例和未知字段
仍拒绝，不新增逐节点映射或修改字段编码。原 90 项对照、191 个身份用例及
31 项桥接检查通过，getter/Proxy trap 调用为零；小 Job 耗时
0.8006169 s、峰值 commit 168,263,680 B，正常退出、无 timeout 或残留。
完整静态准备绑定 1,147 个输入、17 个模块、20 条导入关系，保持原资源门。
随后独立接入终审核对全部 1,173 项输入及产物，
允许按当前准备进行恰好一次完整私有运行；报告
`checkpoint-11-x64-compact-review-20261115/full-integration-review-bridge.json`
的 SHA-256 为
`e0000e28bcc25a27dbfebc1ada072babf60471edddd7c32835d39a6c0062aa6d`。

该唯一完整运行已失败，目录冻结并停止 arena 表示路线。完整 Program 已返回，
但 `getPreEmitDiagnostics` 尚未返回即触发 `arena value cap`，池上限仍为
2,000,000；尚未进入 scope/rich。最后一次 stats 是 Program 返回后的观测：
1,517 个 sources、3,066,992 行、1,935,575 个池值及 184,765,440 B backing
store，不是触顶时的精确状态，不能据差值推算扩大多少容量就能完成。
Worker 正常传回错误 payload 后退出 0，不等于工作完成；随后整命令 28 s
期限阻止 snapshot-after 和 inputs-after 审计，父进程以
`Post-run immutable input audit failed` 退出 1，没有成功 seal。

Job 耗时 28.5840019 s、CPU 31.5625 s、峰值 commit 736,841,728 B，
HostTimedOut=false，最终活动进程为 0。Worker old-generation 仍为
512 MiB，实际 heap limit 为 587,202,560 B；6 GiB / flags 8704 在 Job
恢复前及结束时均核验。本次不是已证明的 OOM，也没有通过原完整容量或时限门。
实际全目录含静态输入、日志、控制及结果共 27 个文件、774,848 B，低于
32 MiB 产物门；此处是文件长度合计，不是磁盘分配字节。

独立后验在新 sibling `parsed-arena-v2-full-postverify-20261115/` 核对
当前 1,147 个输入两遍相同、8,680 个快照文件共 143,926,547 B 全部匹配，
最终 journal 的长度、摘要、padding 及 sequence 4 记录一致，当前 Node
进程不存在。原执行前 1,148 个输入（含 preparation 自身）已验证；执行后
inputs verified=false/count=0、snapshot_after=null，不能用当前 rehash
补作当时缺失的后置证明。`postverify.json` 的 SHA-256 为
`2c735c2a7ead0e64ad5db4ca844a7b5e9638f620bc1d5764e1b2aec0724f1a86`；
`failure-addendum.json` 为
`79151abbf0c46a667d317fa780179ba7d112158f4fa36f15d83b7643411dffe0`。

| 当前验收项 | 结论 |
| --- | --- |
| 私有解析、身份和桥接小检查 | 通过，范围限已记录夹具 |
| 完整 Program 构造 | 已返回，不证明完整 checker 通过 |
| 完整 diagnostics、scope/rich 和语义末门 | diagnostics 失败，后续未进入 |
| 失败现场完整性及当前输入身份 | 独审通过，历史后置审计仍缺失 |
| 生产 full types、callback 及 native 接入 | 未验收，完整第三阶段仍为 false |

不扩大池或资源门、不强制 GC、不减少 roots、诊断或改变查询顺序重试。
现有 retainer 模型没有证明大缓存可排他回收；运行时宽度和对象布局的局部
收益也没有通过完整查询。继续研发前须先取得新的可测表示收益或排他回收证据，
当前没有获完整门支持的替代候选。本轮只封存实验与审计结论，没有生产接入或提交。

## Go 紧凑事实的全变体验收

显式 `CBM_GO_FACTS_PROFILE=chunk_index_v2` 请求 `--chunk-index-v2`，
要求 schema 4、`go-package-facts-5` 和对应 profile；默认 schema 2 与
显式 v1 保留。producer 直接从 typed facts 编码局部字符串和 schema 字典，
native 通过 `CFValue` 读取，不重建旧 JSON。每个 fragment 的类型、符号、
引用及循环身份独立，不按内容外形合并身份。

完整 5,610 文件、218 个变体的生产结果已全部 complete，5,360 个 selected
files 全部 authoritative，variant-blocked 为零，另有 250 个 not-selected
files。215 chunks 共发布 315 fragments，raw 为 93,986,669 B，gzip 为
23,132,064 B，218 次 export attempts。所有每片及累计预算保持原值；
生产耗时 37.6826774 s，Job 峰值 commit 为 1,914,085,376 B。
独立 oracle 通过 71,006,686 项 codec 和 21,660,470 项语义内容检查，
完整包键、context、manifest 与 fragment 摘要均核对。内容核验不等于
独立编译器目标正确性证明。

native 首两次完整消费在原 64 MiB 投影门拒绝。只读调试定位 gateway 的
两个 variant：72,594 条原始记录实际只有 36,297 个完整 occurrence，
原父层按全部 variant 数量预留结果行，账本超出 3,936,834 B。现在排序后
按实际 occurrence 数分配共识行，保留每条原记录的 whole / callee aliases，
实际 alias conflicts 在分配前计费。临时索引释放后仍保守计入账本；
独立数据核验得到 21 个冲突，完整记账 66,402,202 B，仍低于原上限。
child 不再分配后续不会消费的别名索引，全部 child rows、类型 arena 和
辅助结构仍计费。没有缩减变体、合并类型身份或提高预算。

新 UBSan trap 程序
`71cb3074e31c2de2d8d3c4ed211cdfa7bfba2ab053820bc2eac6dd377cc01d0d`
通过 82 项原生回归，另有 1 项既有 Windows symlink SKIP。新增边界回归
同时证明无实际别名冲突可以准入，真实冲突数组超出剩余额度时必须拒绝。
首次门命令误选了不存在的 suite，保留失败输出；正确五组已完整重跑通过。

同一程序的完整 native 预验、消费和 finish 均通过：487,078 sites，其中
exact 145,024、external 264,092、unknown 77,962，250 个文件没有权威 view。
读取的声明基线有 61,820 个节点。耗时 13.5124092 s，Job 峰值 commit 为
289,939,456 B，exit 0、无 timeout、无残留进程；原 300 s / 6 GiB 门不变。
五棵输入树的 49,908 个文件前后完全相同，315 个片段及全部冻结绑定保持一致。
独审重新核对 1,006 个唯一文件；五树部分复核已封存记录，没有另做全树哈希。
整个过程未执行目标代码。

同一程序的全部 17 项流水线回归通过，包含 v1 / v2 模式一致、owner 生命周期、
live NOOP 及晚期篡改保库。完整快照的四轮均 exit 0、无 timeout 或残留进程，
每轮继续使用原 300 s / 6 GiB 聚合 Job commit 门。

| 模式 | 耗时 s | Job 峰值 commit B |
| --- | ---: | ---: |
| seq | 192.7833002 | 2,562,355,200 |
| par | 127.2991621 | 2,695,454,720 |
| spill | 126.8359787 | 2,090,528,768 |
| repeat NOOP | 60.5484675 | 1,981,079,552 |

四库各有 95,862 个节点、561,333 条边和 718,341 个调用站点，包含 `::missed`
项目的全部记录。以 seq 为基准，其他三库各 6 类双向 SQL 差集均为零，
8 项完整身份及属性摘要相同；7,454 项源码和控制文件、7,421 个调用文件及
3 项 semantic inputs 均核对。Go 准入始终为 487,078 sites，没有 selected
variant fallback；TS 继续保留当前 lexical partial 和真实诊断。

repeat 实际走 `semantic_manifest_equal` live NOOP，数据库长度与 SHA 和原 par
逐字节相同。原捕获脚本预写的 force-full 断言拒绝这次 NOOP，其失败结果原样保留。
另经独审的只读后置入口重新绑定全部原始证据、完整 Go / TS context 与 coverage，
复算全部摘要、四库差集及五树前后哈希后通过；没有重跑或修改原流水线。
补验明确保留 `OriginalCapturePassed=false`，不将原脚本失败改写为通过。

本批验收 Go compact v2 的生产、原生消费和当前部分覆盖下的流水线一致性，
不证明独立逐站点目标正确性、旧 v1 数据库全等或完整第三阶段。证据位于
`.tmp-compiler-rollout/go/compact-capacity/`、
`go/compact-native/build-7/`、`go/compact-native/attempt-3/` 和
`go/compact-pipeline/attempt-1/`。前两次失败和私有诊断均保留；
最终 SQL 证据为 `repeat.noop.capture.json` 和 `repeat.noop.audit.json`，
完整第三阶段仍为 false。

## Go v1 已验收基线

显式设置 `CBM_GO_FACTS_PROFILE=chunk_index_v1` 时，runner 请求 helper
`--chunk-index`，要求 schema 3、`go-package-facts-4` 和对应 profile；默认仍为
schema 2。完整文件清单按精确 package ID 集合分组，只在文件边界拆分，每个
候选中的各变体保留独立 exporter、局部类型和符号身份，不按 JSON 外形去重。
共享文件仍要求完整变体及站点共识；不完整成员保留原生解析。

每块实际 raw 合计不超过 32 MiB、站点不超过 100,000，各变体保留 50,000
types / symbols 门。累计 referenced gzip 仍为 32 MiB，expanded 为 256 MiB，
实际编码工作为 512 MiB，export attempts 不超过选中文件数的两倍。拒绝候选的
编码工作也计费；整组预算预留后才发布，单次 canonical 编码后填充固定头。
默认 schema 2 的协议和限额未放宽。

完整 5,610 文件、218 变体的真实生产结果为 127 complete / 91 unprocessed，
3,447 authoritative / 1,913 variant-blocked selected files，另有 250 个
not-selected files；128 complete chunks / 88 unprocessed chunks，发布 188 个
片段，133 次导出尝试。raw 为 263,412,410 B，gzip 为 20,773,152 B，编码工作
为 311,048,355 B。88 组被累计 compressed / expanded 门拒绝；不能仅根据剩余
额度将每个拒绝归因于某一个分支。独立验证通过 14,634,535 项检查，完整
218 个键、context 和 manifest 均核对，8,680 个冻结文件保持不变。
生产耗时 34.047 s，Job 峰值 commit 为 1,924,149,248 B。

原生消费者先完整预验并复制声明目录，再释放输入图，按块顺序 acquire / release
单个活跃 view。gzip 必须恰好一个完整 member，无尾随数据，raw / gzip 双摘要、
局部引用、原变体共识及源文件身份均校验。rebind 共享私有 transport 引用计数；
结果中的目标、原因和类型在 view 释放前按已有路径拥有独立存储。并行模式先
顺序消费 Go，再并发处理其他语言；spill 和增量复用相同生命周期。

外层数据库发布、frozen commit 和 live NOOP 前重新 seal，delta 成功后保留
transport 至外层；同一 pipeline 对象再次运行时清除上次 owner。64 MiB 是投影
与辅助结构的准入账本，不是 arena 或进程 RSS 的绝对峰值。预验、消费和两次
seal 可能读取压缩数据四次；rebind 还可能增加一次完整预验。

UBSan trap 构建的原生检查为 76 PASS / 1 既有平台 SKIP，流水线 15 项回归全部
通过，包括完整 chunk 的模式 / NOOP、rebind 生命周期、同对象 full / changed /
NOOP，以及 seq / par / spill 在两个发布边界的 6 个晚期片段篡改保库场景。
Go helper 为 31 个顶层、21 个子用例通过，1 个既有 Windows symlink SKIP，
vet 通过。frozen / live NOOP 的晚期篡改目前只有连接源码审查和底层 finish
反例，未声称完成直接 mutation 回归。

第一次真实 seq 在 300.056 s 超时、exit 124；输入前后完整摘要相同，没有发布
数据库。源码审计发现 5 处对象数组循环反复调用从头扫描的 `yyjson_arr_get`，
改用顺序迭代，检查体、次序和身份规则不变。固定同一 188 个片段与只读基线，
新旧消费均为 325,124 sites，其中 exact 95,905、external 177,090、unknown
52,129，2,163 个文件无 authoritative view；完整预验、消费和 finish 均通过。
单次测量从 194.281 s 降至 55.371 s，Job 峰值 commit 分别为 360,333,312 B
和 389,214,208 B；计数相等不等于逐站点语义全等，也不证明稳定性能或内存改善。

同一最终程序在完整快照上运行四轮，全部 exit 0、无 timeout、无残留进程，
维持 300 s / 6 GiB 聚合 Job commit 限制；每轮独立缓存，repeat 从本轮
par 的封存数据库复制后重新索引。

| 模式 | 耗时 s | Job 峰值 commit B |
| --- | ---: | ---: |
| seq | 232.4716159 | 2,640,642,048 |
| par | 179.3993305 | 2,867,474,432 |
| spill | 178.4883129 | 2,213,642,240 |
| repeat | 248.6649655 | 2,736,947,200 |

四库各有 95,867 个节点、561,444 条边和 718,341 个调用站点，比较包含
`::missed` 项目的 33 个节点及 32 条边，没有过滤例外。以 seq 为基准，
其余三轮各 6 组双向 SQL 差集均为零，8 项完整语义及属性摘要全部相同。
7,454 项源码及控制文件路径和 SHA、7,421 个调用文件及完整 Go 清单均核对，
另有 3 项 semantic inputs；Go 准入始终为 325,124 sites。TS 仍为 lexical
partial，保留 1,459 个文件、257,642 个 observed sites、2,056 个准入站点和
17 条真实诊断。冻结源码、原始 seeds 及 analysis module cache 每轮前后
逐文件完全相同。

真实 repeat 日志为 `incremental.force_full`，直接原因是
`typescript_compiler_context_changed`，没有 `incremental.noop`。
完整 chunk 的 NOOP 由前述合成回归单独证明。这里验收的是当前部分覆盖下的
运行模式一致性，不是独立编译器目标正确性证明或旧原生基线全等证明。

当前程序 SHA-256 为
`ab112aa0bd37d69cd7f4f402a012e0fb3720c7adde0e9b4c15894e212ae36044`。
证据在 `.tmp-compiler-rollout/go/chunk-index/attempt-2/`、
`go/chunk-native/attempt-3/`、`go/chunk-pipeline/attempt-2/` 和
`chunk-gates-*-6.*`。前次失败输出保留，全部限制仍为原值，未执行目标源码、
测试、插件、安装或 lifecycle。当前 profile 仍为部分覆盖，完整第三阶段验收
保持 false。

## Go 依赖闭合与类型减量

在独立 module/build cache 中补齐原冻结 go.mod 缺失的 8 个精确版本，归档和
go.mod 均通过原 go.sum 的双 h1 校验；原 Magpie、源码快照、go.mod/go.sum 和
原始 seeds 未改。离线 preflight 保留完整 Go list，778 个 package rows 的
Error、DepsErrors 和 Incomplete 均为零，manifest 选中的 218 个变体均有 export。
这证明依赖元数据前沿闭合，尚不证明全部 source checker 成功。

新环境的旧 helper 冷、热运行均为 7 complete / 211 unprocessed / 28 authoritative
files，完整清单仍是 5,610 个文件、218 个变体。依赖补齐使早排序的大包成功导出，
随后更早遇到累计 32 MiB 片段字节门；未处理变体不能计为检查通过。
旧环境的 94/36/88 及其生命周期验收继续保留，新环境没有替换这份已接受基线。
7 片共 10,852,391 B、25,140 types、5,590 symbols 和 19,713 sites，冷态
7 rebuilt / 0 reused，热态 0 / 7；完整 index、218 个包键及片段字节一致。
独立只读核验通过 18,991 项检查，见
`.tmp-compiler-rollout/go/dependency-closure/attempt-1/review/report.json`。

本轮 exporter 仅复用直接 Basic 子对象相同的 pointer、slice、array、map 和
channel 包装身份，仍区分数组长度、channel 方向和 map key；Named、Alias、
TypeParam 及其他复合 child 不合并。审计发现一般 wrapper 去重会改变 C 消费者
按 ID 裁剪循环的结果，因此拒绝该范围，并保留递归 Node.Next *Node 的反例。
未按 JSON 外形合并类型、截断外部库类型或提高预算，schema 保持原样。

新 helper 的完整自测为 19 个顶层及 9 个子用例通过，1 个 Windows symlink
权限跳过，vet 通过。完整清单冷运行仍为 7/211，7 片减至 21,671 types 和
10,697,274 B，删除 3,469 个重复记录、减少 155,117 B；符号和站点数量不变。
这是类型表示的减量，不构成新增包覆盖或完整第三阶段验收。
独立事实核验通过 8,916,565 项检查，所有旧、新类型从符号和站点根双向完整覆盖，
仅允许相同原 Basic child ID 的包装多对一，全部非引用属性精确相等，无归一化。
热态 7 片字节和全部包键相同；8,680 个快照文件完整清单、长度和 SHA 保持不变。

固定当前 runner 分别消费新旧 helper：整仓均为 95,883 个节点、562,144 条边、
718,341 个站点，6 组双向 SQL 差集全部为零，8 项完整属性摘要相同，保留所有
node/edge properties 字段。两轮实际准入均为 2,158 个 Go 站点，含 1,142 个
外部目标及 405 条 compiler CALLS；未发生整批 helper fallback 或 projection
failure。consumer 仍要求共享文件的全部变体完整，不能将片段内 19,713 个站点
等同准入数量。证据见 `.tmp-compiler-rollout/go/identity-interning/` 的
`verification.json` 和 `verification-db.json`。

新 helper 冷、热耗时分别为 25.465 s、24.190 s，Job 峰值 commit 分别为
1,289,441,280 B、1,158,213,632 B；原生整仓旧、新轮分别为 157.184 s、
156.209 s，峰值为 2,015,387,648 B、2,059,194,368 B。所有运行保持 6 GiB
聚合 Job commit 和 helper 60 s 预算，进程树终态为空。这里记录实际成本，
不声称单次测量证明速度或峰值改善；commit 限额也不是 RSS 限额。

依赖下载的 8 个重复解包目录已按归档逐成员比对后清理，共 6,575 个文件、
56,928,758 B；24 份 zip/mod/info 归档长度及 SHA 保持相同，独立复核确认目标
目录全部不存在。保留独立 analysis cache 供容量工作使用，没有删除原始 seeds。
验收后的重复 native-before 数据库无损压缩至 114,756,174 B，单成员流式回验
长度及 SHA 相同，再删除原始 1,043,070,976 B 数据库和 8,752,640 B 拒收程序；
47 份保留文件的完整集合及哈希不变，当前 native-after 数据库继续保留。
清理计划和终态报告见同目录 `cleanup-plan.json`、`cleanup-report.json`；
以后重跑绑定原始路径的对照脚本前须从 ZIP 还原并核对原始字节。

## Go 整清单容量诊断

私有诊断程序保留原完整清单、每包预算和 checker，只将 `indexFragment` 改为
编码后记录尺寸并丢弃，不写片段、缓存或 consumer 数据库。独立校验通过
21,515 项检查：218 个包变体全部完成分类，未到达为零；216 个包实际编码，
均在单包 32 MiB 内，另外 2 个在编码前触发 `type or execution budget exceeded`。
失败变体是 `internal/gateway [internal/gateway.test]` 和
`internal/provider [internal/provider.test]`（均属 `github.com/yetone/magpie`）；
它们没有字节测量，不能把其容量当作零。

216 个实测片段合计 247,600,777 B、580,309 types、126,589 symbols、
406,383 sites；字节为现有累计 32 MiB 门的 7.379 倍。最大单片为 agent 测试
变体的 30,541,049 B、44,097 types 和 60,764 sites。这给出了累计字节与站点
容量的实测下界，不能只靠局部类型减量或调高某一个限制解决整仓准入。

运行耗时 34.513 s，Job 峰值 commit 为 2,704,023,552 B；保持 helper 60 s、
聚合 6 GiB 和外层 300 s 限制，退出码为零，进程树终态为空。stdout 和 stderr
合计 2,290,414 B；诊断 stderr 另有 64 KiB 累计写入限制，联合大小只是实测
验收门。8,680 个冻结文件的完整集合、长度及 SHA 不变，全部包键经独立算法
重算一致，成员关系未变。

所有 fragment 均为空，complete、authoritative、rebuilt 和 reused 数量均为零。
这是完整诊断遍历，不是完整生产事实；原 Go 准入仍为 7/211/28。证据在
`.tmp-compiler-rollout/go/capacity-census/attempt-1/review/verification.json`。
该轮 loader 仍保留已检查包、AST 和类型图，本次测量不证明逐包工作集有界。

## Go 已导出包的语法引用释放

schema 2 进入下一个选中包前，仅释放前一个完整 variant ID 的直接 AST 和
`types.Info` 引用。提前递归检查的依赖仍保留自己的导出机会，普通包和内部
test variant 分别处理；Types、Fact、声明位置、源码和 file set 继续供后续
导入使用。最后一个包，以及缓存命中后被晚到 import 新建的语法，仍可能驻留
到 analysis 返回，因此这不是全生命周期工作集有界的实现。

完整自测为 21 个顶层及 9 个子用例通过，1 个 Windows symlink 权限跳过，
vet 通过。新增用例核对精确 variant 清理、后续方法与泛型引用，以及仅改调用方
时依赖片段的字节级缓存复用。

以同一完整输入、checker 和诊断方式比较释放前后：218 个变体全部分类，
216 个成功编码包的完整 payload SHA、字节数、类型、符号、站点和预算判断
逐项相等，另外 2 个编码前失败的 ID、状态和原因相同。除 helper 身份及其
独立重算的键外，完整 index 相等；与锁定 baseline 的 context 也仅 helper SHA
改变，工具、环境和全部其他字段相同。8,680 个快照文件的集合、长度及 SHA
不变。主报告通过 21,865 项检查，独立 context 补验通过 14 项检查。

两轮耗时为 34.413 s 和 34.090 s，Job 峰值 commit 分别为 3,043,622,912 B
和 1,622,384,640 B；固定 6 GiB、helper 60 s 和外层 300 s 预算，均 exit 0、
无 timeout、无残留。单次对照不证明稳定性能收益或 RSS 上界。该诊断没有发布
fragment、缓存事实或 consumer 数据库，生产准入仍为 7/211/28，完整第三阶段
尚未通过。证据在 `.tmp-compiler-rollout/go/syntax-release/attempt-1/` 的
`verification.json` 和 `supplemental-context.json`。

## Go 逐文件闭包容量诊断

在同一完整 checker、context、manifest、类型身份和原预算下，仅对前述两个
超限 test variant 逐 AST 文件使用全新 exporter。每片保留所有声明和调用根的
完整类型、符号引用闭包，编码后丢弃，不写事实片段、缓存或 consumer 数据库；
其余 216 个包继续整包导出，完整 payload SHA、长度和数量与已接受结果相同。

| Test variant | 完整文件数 | 最大 types | 最大 symbols | 最大 sites | 最大 JSON B | 编码量合计 B |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| gateway | 1,485 / 1,485 | 10,816 | 2,121 | 4,407 | 3,738,040 | 1,055,285,466 |
| provider | 899 / 899 | 3,245 | 626 | 1,081 | 947,634 | 233,176,874 |

两行均为 `github.com/yetone/magpie/internal/<name>` 的完整
`[github.com/yetone/magpie/internal/<name>.test]` 变体身份。2,384 片全部到达、
成功且符合原单片 50,000 types、50,000 symbols、100,000 sites 和 32 MiB
限制，没有 timeout 或未开始记录。独立验证通过 52,390 项检查，包含完整
8,680 文件快照、218 变体及其独立重算包键、全部成员关系、声明根和实际调用
span 的有序摘要；没有通过只比较数量或改变输入取得成功。

8 项合成自检全部通过，包括单个 signature 根需要 50,002 类型时按原门拒绝。
唯一容量运行耗时 51.401 s，Job 峰值 commit 为 1,722,556,416 B；helper
60 s、聚合 6 GiB 和外层 300 s 限制均未改变，exit 0、进程树终态为空。
metadata JSONL 合计 2,121,516 B，受 4 MiB 累计硬限制；stderr 为
51,863 B，受 64 KiB 累计硬限制。RSS 采样有 3 次读取失败，Job commit
不是 RSS，也不能据此声称全生命周期工作集有界。

两包逐文件编码量合计 1,288,462,340 B，重复闭包成本很高。这个结果证明
逐文件边界在当前输入上可完成导出和闭包验证，尚未证明与整包消费的投影语义
等价；也没有为新协议建立累计磁盘或重复处理工作量契约，不能据此将全部片段
无界写入缓存。原 schema 1/2 累计门和生产准入 7/211/28 均不变，完整第三阶段
仍未通过。

证据在 `.tmp-compiler-rollout/go/file-closure/attempt-1/`。最终
`verification.json` 为 15,573 B，SHA-256 为
`ba4e98f4999dc1e315daecf81108958c35b0ae96e48448b0daaaa9e5a8faac5a`。
私有 source、runner 和 verifier 在容量运行前冻结，原始报告未覆盖。独立审计
逐项重读全部 JSONL、216 条原始日志、47 份输入绑定和完整快照，无阻塞发现；
`audit.md` 为 7,878 B，SHA-256 为
`0b6ab81b30e1a52e2dc09d010e7958d2e27d0caf067c2a38e0cce559cd5a703e`。

## Go 共用文件导出路径与闭包身份回归

生产 `analyze` 的两遍 AST 遍历现共用 `exporter.exportFile`；schema 1/2
仍在每包内保留同一个 exporter，文件准入、defs 后 calls 的顺序、累计预算、
错误行为、局部 ID 和缓存协议不变。没有接入新的分块输出或增加磁盘额度。

新增夹具在同一次 checker 图中比较整包导出与 fresh per-file exporter：
从精确声明及调用根建立可逆的 type/symbol ID 映射，比较全部标量、有序引用、
成员、声明和调用 span，再回查实际 compiler 对象及已有 Basic wrapper 合并
规则。所有文件闭包行必须可从根到达；递归 Named/Alias、泛型、receiver、
私有字段、跨文件目标、无调用文件及动态 dispatch 均有断言。负例拒绝双节点环
变自环、节点合并或拆分、标量及顺序变化、零或缺失引用、同数量调用站点替换。
另核对同一 exporter 的第二次文件遍历不能重置站点预算，取消后保持原空结果。

完整生产测试为 24 个顶层及 16 个子用例通过，1 个既有 Windows symlink
权限跳过，vet 通过；私有诊断的 4 项自检也全部通过。README 的显式 test/vet
命令已包含新增测试文件。

保留同一完整输入、checker、原单包预算和诊断 logger 做一轮对照：216 个包
的完整有序 payload 日志逐字节相等，另外两个编码前失败的 ID、状态和原因
相同。全部 218 个键经独立算法重算；完整 index 只改变 helper 身份和相应键，
其余 context、全部捕获环境、成员关系及 8,680 文件快照均相同。运行耗时
34.299 s，Job 峰值 commit 为 1,389,154,304 B，原 6 GiB、helper 60 s 和
外层 300 s 均不变，exit 0、无 timeout 或残留。RSS 有 1 次采样读取失败，
这些单次数据不证明稳定性能改善或工作集上界。

证据在 `.tmp-compiler-rollout/go/shared-file-export/attempt-1/`。冻结 verifier
首次因 Windows 默认 GBK 解码含中文的测试源失败，原脚本及失败报告保留。
独审后的 wrapper 以显式 UTF-8 重用同一冻结算法和原始运行证据，未重新运行
helper；`verification-utf8.json` 通过 21,749 项检查，为 20,161 B，SHA-256 为
`ae5271196d8a6dc9b41b45eba170925a3b3d902a2c87a537a74ff88b98621075`。
独立源码及运行证据审查无阻塞，309 条绑定断言覆盖 64 个唯一文件，全部匹配。
`audit.md` 为 8,068 B，SHA-256 为
`edd0ed1f3aa5e9d93e47ab820219edeb906dc52da0d4d73c50473369ec9d3b59`。

这批证明共用遍历的行为兼容及夹具闭包身份，不证明两个大型 test variant
的整包消费投影等价。没有发布片段、事实缓存或新 consumer 数据库，原准入
基线仍为 7/211/28；累计字节、native 生命周期及新分块协议仍待完成。

## Go 外部 API 架构边

编译器将调用确认为外部目标后，原生解析的严格拒绝门原先会提前结束，连带跳过
路由注册、HTTP 和进程启动提取。现在串行及并行共用一条受限路径，仅接受 raw
调用与编译器事实在 caller、非 legacy span、原始 callee 和 canonical target 上
精确一致的 Go 站点；同站事实冲突继续拒绝，不通过 registry 猜测内部 CALLS。

该路径复用现有 Go 进程 API 表，另精确识别 `net/http` 和 `ServeMux` 的
`Handle/HandleFunc`，以及包函数和 `Client` 的 `Get/Head/Post`。
`Header.Get/Set` 和其他库的同名 API 不进入 HTTP 恢复路径，动态与未知 URL
或路由不生成具体目标。进程参数缺少完整值时保留 `<dynamic>` 的 SPAWNS。
`PostForm` 尚不在现有 HTTP method 分类器的支持范围，没有将其冒记为 POST。
外部 API 身份不证明处理器参数的绑定，因此这条恢复路径只保存 Route 和注册
CALLS，不生成 HANDLES。整仓审计已发现局部 `register/authorize/token` 闭包
被全局同名查找错连的 6 条边；`f.mcp` 的现有引用也没有精确目标。本轮不扩展
回调协议或借名称猜测处理器，真实处理器绑定仍是后续缺口。
缺工具回退沿用原生路径，仍保留其既有的 6 条同名误连；本次增强路径没有将其
重新引入。历史组合库的 HANDLES 总数为 5，争议的 7 条均不在其中。

先统一重编 467 个 C 单元，再仅替换回调边界修正涉及的 2 个对象并复验全部输入。
回调边界修正后的四组 compiler suite 共 77 项通过，1 项因 Windows symlink 权限跳过。
新增回归覆盖 alias/dot import、同名内部诱饵、局部闭包遮蔽、Header 以及 9 类
身份拒绝条件，串行、并行和 spill 的架构结果一致。旧 HEAD 生产对象会丢失架构
结果，回调边界修正前的对象会多出 2 条 HANDLES；两次红测各为 8 项通过、
1 项预期失败，最终回归要求 HANDLES 为零。独立静态审查未发现阻塞问题。
辅助 spawn suite 的 JS `start → node` 用例在新旧 runner 上均失败，单列为既有
限制，不计入上述 77 项通过。整仓与依赖变更结果见本节后续记录。

## 语义版本 33 的 Go 依赖验收

使用回调边界修正后的 runner（SHA-256 `84fbced4…7b38`），在独立源码、Git、
module/build cache 副本上完成变更和恢复。后续 Python、HTTP 及进程参数修正
使用另外的程序，其验证范围在下节单列。
源码本体仍为 8,680 个文件；原快照及副本的 Git 各 8,625 个文件、264 个目录，
精确仓库根、8,677 个 tracked entries 和配置在各阶段前后保持相同。
此前缺少根 `.git` 而只有 93 个成功包、遗漏空目录而回退父仓库，以及包含错误
HANDLES 的旧尝试均保留为失败或缺陷证据，不计入本次验收。

完整清单含 218 个 Go package/test variants：94 个 complete、36 个 failed、
88 个 pending。472 个文件具有编译器权威，消费 35,587 个 Go 站点；Go 文件
清单为 5,610 个，原生调用文件仍为 7,421 个。所有运行明确为 partial，
不能把这些结果解释为全部 Go 包或完整第三阶段通过。

两个 facts cache 从空开始；Go 构建缓存已有历史内容，因此这里的 cold 仅指
facts cache。producer 依次为冷态 94 rebuilt / 0 reused、热态 0 / 94、
变更态 3 / 91、变更重复 0 / 94，恢复态 0 / 94。唯一源码变更为独立副本的
`internal/mcpauth/mcpauthtest/fake.go` 末尾追加 35 字节注释，最后逐字节恢复。
独审核对全部 218 个键，恰好 3 个 complete 包变化，91 个成功片段原始字节
不变；74 个诊断键变化单独记录，没有计作新增成功包。

变更已有库与同态 fresh 库的六组双向 EXCEPT 全零，八组完整规范化摘要相等，
包含全部站点、节点及边属性。原始与变更态仅许可该文件的精确源码摘要字段
变化；恢复已有库与原始基线再次全部相等。changed 独审的 3,498 个检查门和
restored 独审的 4,308 个检查门均通过，审计前后数据库字节保持不变。

| 本轮运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值 commit 字节 |
| --- | ---: | ---: | ---: |
| native baseline | 82.057 | 151.188 | 2,974,236,672 |
| native changed-existing | 114.830 | 188.219 | 2,831,425,536 |
| native changed-fresh | 81.157 | 149.484 | 2,832,195,584 |
| native restored-existing | 114.008 | 188.797 | 2,845,315,072 |
| producer cold | 30.242 | 37.359 | 2,114,461,696 |
| producer warm | 29.063 | 36.312 | 1,880,260,608 |
| producer changed | 27.895 | 33.391 | 1,936,097,280 |
| producer repeated | 28.491 | 36.484 | 1,938,309,120 |
| producer restored | 29.250 | 35.375 | 2,048,700,416 |

九次测量均 exit 0、无 timeout、活动进程归零；固定 6 GiB 聚合 Job commit
限额在 resume 前和结束后均回读通过，flags 为 `0x2200`。commit 不是 RSS，
20 ms working-set 采样各有 2 至 15 次读取失败，短峰可能遗漏。热态正确复用
不等于整轮明显提速；这些同机单次观测不构成普遍性能承诺。
runner、467 个 C 源、5 个支持输入及 638 个对象均绑定；完整传递工具链
仍未绑定。证据在 `go/v32-dependency/attempt-4/` 及
`go/v32-dependency-review/handles-binding-review/{changed,restored}-report.json`。

## 当前程序的 Go 生命周期补验

最终 `8977be35…ab5295d` runner 在独立 `go/v32-dependency/attempt-5/`
完成全部 12 个阶段。此前 `84fbced4…7b38` 的结果继续作为历史记录；本轮重新
复制完整源码、Git、module/build seeds，并绑定当前 runner、构建和测试证据。
原始与副本各保留 8,680 个源码文件、8,625 个 Git 文件和 264 个 Git 目录；
所有阶段检查精确仓库根、tracked entries、配置、原始种子及缓存连续性。

输入仍是 5,610 个 Go 文件和 218 个实际 variants：94 complete、36 failed、
88 pending，472 个文件具有权威。冷、热、变更、重复、恢复的 producer
rebuilt/reused 依次为 94/0、0/94、3/91、0/94、0/94。仅在独立副本的
`fake.go` 追加同一份 35 字节注释，最后精确恢复；所有 218 个包键均已比较，
恰好 3 个成功包重建，91 个成功片段不变，74 个变化的诊断键另计。
恢复后 94 个成功片段均与原始片段相同。cold 仍只指 facts cache；
Go build cache 从已有 4,198 个文件的种子开始，不代表冷编译器缓存。

changed 审计的 4,888 个检查门和 restored 审计的 5,730 个检查门全部通过。
变更已有库与同态 fresh 库的六组双向 SQL 差集全零，八组完整属性摘要相等；
恢复已有库与基线也全部相等。基线到变更态仅许可该文件的源码哈希字段变化，
包含完整节点及边属性，不只比较数量。审计前后三库字节不变，九个 SQLite
sidecar 均不存在；SQLite 使用只读连接，临时文件限定在本轮审计目录。

| 本轮运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值 commit 字节 |
| --- | ---: | ---: | ---: |
| native baseline | 90.595 | 229.734 | 3,503,386,624 |
| native changed-existing | 118.067 | 192.797 | 2,921,660,416 |
| native changed-fresh | 83.741 | 152.625 | 2,753,409,024 |
| native restored-existing | 120.955 | 196.734 | 2,747,969,536 |
| producer cold | 31.438 | 38.141 | 2,009,346,048 |
| producer warm | 31.410 | 37.281 | 2,040,172,544 |
| producer changed | 30.945 | 36.797 | 1,899,786,240 |
| producer repeated | 30.932 | 37.656 | 1,864,962,048 |
| producer restored | 31.819 | 37.422 | 1,882,779,648 |

九次测量均 exit 0、无超时和残留子进程，启动前和结束后的 6 GiB 聚合 Job
commit 限额及 `0x2200` flags 均回读通过。commit 不是 RSS；20 ms working-set
采样各有 3 至 198 次读取失败，短峰可能遗漏。这些同机单次观测不构成普遍
性能承诺，热缓存正确复用也不代表整轮明显提速。

本轮核对当前 467 个 C 源、5 个支持输入和 171 个留存共享对象；另外 467 个
已退休对象只与原封存的 path/length/hash 元数据比对，没有将其描述为当前输入。
完整传递工具链和字节相同重建仍未证明，未执行目标源码、测试或插件。
两份实际报告在 `go/v32-dependency-review/final-runner-review/`：
`changed-report.json` 为 3,851,264 字节，SHA-256
`f6a9e24a29c28e21730884305c02165c97444b15325e70e2481e359c918c4128`；
`restored-report.json` 为 4,777,472 字节，SHA-256
`83dff607097e0aa613a441dfdf3bf9b49e6e752fc6fcdc91fd59c0c051807a06`。
本轮只补齐当前 runner 的部分 Go 生命周期验收，完整第三阶段仍为 false。

## 整仓对照发现的 Python 差异

首次缺工具对照的六组双向 EXCEPT 全零，八组完整摘要中仅边属性不同。
逐条规范化多重集比对确认，562,135 条边中恰有一条差异：
`internal/pii/guard/coreml_gen.py:41` 的 `range(12)` 都指向 `builtins.range`，
但旧并行库置信度为 0.28，新串行库为 0.55；目标、参数、位置、策略及候选数
完全相同。原失败库和审计保留，没有对属性摘要增加例外。

根因是串行调用只保留有图节点的 import，并行调用还通过共享构建器保存 Python
外部 import 元数据。该文件没有 IMPORTS 边，只有并行路径会触发不可达候选的
置信度降权。现在串行 Python 调用复用相同构建器及对应释放函数；其他语言及
FastAPI 的独立路径沿用原实现。回归使用一个外部 import、顶层和函数内
`range(12)`、两个同名候选，比较串行、并行及 spill 的完整 CALLS 属性。
原测试快照也补上完整属性，以免仅比较 `strategy` 漏掉置信度差异。
新用例在旧生产对象上恰好失败一项，其他 77 项通过、1 项平台跳过；修复后四组
compiler suite 为 78 项通过、1 项跳过，三种模式的完整调用快照一致。

上述 Go 依赖生命周期报告仍绑定回调边界修正后的原 runner。Python 修正后的
程序另做以下整仓消费和模式一致性验收，不能把旧报告改称新程序的依赖变更实测。

## Python 修正后的历史整仓一致性

Python 修正后的 runner SHA-256 为
`be8f5cb0b30472c22b029ab0ccda607d0a52814c5521d9f68bae85ad8539f053`。
其 `whole/next-3/` 六组双向差全零、八组完整摘要相等，模式一致性通过；后续
逐边人工复核仍拒绝架构语义：新增 HTTP_CALLS 中有 3 条把动态 URL 表达式的
字符串片段当成完整地址。模式结果相等不能证明这些地址正确，next-3 不晋升为
最终语义验收。该目录的数据库、机器审计、日志及人工拒绝证据继续保留，
失败的 `whole/next-2/` 数据库和审计也保留。完整第三阶段验收仍为 false。

## 完整 HTTP 参数修正

根因是 raw call 的 `first_string_arg` 可能只表示动态表达式中的首个字符串
片段，并不证明完整实参。共享 Go 外部调用路径现在要求首项参数位置为 0、
非 keyword，并读取 `args[0].value` 的完整值。路由分类使用该值重设栈上副本的
`first_string_arg`，值为空时不进入可回退扫描的路由解析；HTTP URL 分类也只
读取同一个完整值。动态表达式的片段不再生成具体 Route 或 HTTP_CALLS。
串行与并行继续共用此门禁，既有 caller、span、callee、target 精确匹配和
冲突拒绝规则保持不变。该次 HTTP 增量未改进程分类和 SPAWNS；
HANDLES 仍不恢复。

原外部架构用例增加 3 个动态 GET 和 1 个动态 HandleFunc，保留静态 literal、
alias/dot import、Header、遮蔽及进程启动断言。有效红测为
`http-argument/red-next/`：旧生产对象上 77 项通过、1 项预期失败、1 项平台跳过，
唯一失败是外部架构用例。该次 metadata 为 25 files / 24 sites，实际触达服务
断言：routes 为 7、HTTP_CALLS 为 3，超过应有的 5 和 1。首次 `red/` 因误写
files=29 而提前失败，原始证据保留，不计作该语义红测。

修复后仅重编 `pass_parallel.c` 和 `test_compiler_pipeline.c`，复用其余 636 个
对象，仍绑定全部 467 个 C 源、5 个支持输入和 638 个对象。四组 compiler suite
为 78 项通过、0 项失败、1 项 Windows symlink 权限跳过，exit 0、无 timeout。
外部架构用例在串行、并行和 spill 中均验证固定计数、合法目标、动态参数拒绝
及完整服务清单相等。独立增量审查未发现阻塞问题，但不替代整仓逐边验收。

该次历史 HTTP runner SHA-256 为
`8e8ab37db8de614878b1fcdac0e5197fde2196b1b06be9541c90a91f930b0dd1`，
长度为 429,650,944 字节；`build.json` SHA-256 为
`a267f2c849af3439c63164006b355c00575bb42bdcf30c6b2cf8b23a4302fc2f`，
长度为 253,315 字节。证据在 `external-architecture/http-argument/`，包括
失败 red、有效 red-next、green 的源码快照、构建和原始测试日志。
使用该程序的 `whole/next-4/` 组合矩阵只完成 seq、par 和 same-DB repeat，
随后发现动态程序前缀仍会产生错误 Process 目标，因此停止；spill 和最终审计
未运行。已有数据库、运行记录和未完成证据全部保留，不作为最终整仓验收。

## 完整进程参数修正

HTTP 修正后的外部编译器路径仍会把 `Command("prefix" + addr)` 或
`CommandContext` 的程序参数片段当成固定名称。现在只在该共享外部路径中，
沿既有 Go API 表的参数位置检查完整值：Command 为位置 0，CommandContext
为位置 1，且必须是非 keyword 参数。没有完整值时，在原 emit 前把
`spawn.program` 降为 `<dynamic>`，继续保存 SPAWNS。普通原生和缺工具路径
未改；已有 HTTP 完整参数门禁、精确站点要求和 HANDLES 边界不变。

原外部架构用例另加 alias Command 和 dot CommandContext 两个动态程序站点，
分别属于两个 caller；metadata 为 25 files / 26 sites。预期四个静态程序和一个
共享 `<dynamic>` Process，总计 6 条 SPAWNS，并拒绝 `unproven` 具体目标，
同时继续拒绝动态 HTTP 和路由。有效红测在旧 HTTP 生产对象上为 77 项通过、
1 项预期失败、1 项 Windows 跳过；唯一失败确实到达服务计数：实际 Process
为 6 而预期为 5，SPAWNS 为 6，route 和 HTTP 保持 5 和 1。

修复后四组 compiler suite 为 78 项通过、0 项失败、1 项 Windows symlink
权限跳过，exit 0、无 timeout，耗时 92.783 秒。该用例在 seq、par、spill
三种模式比较完整服务清单，静态正例、动态降级和拒绝断言均通过。
独立增量审查为 0 项发现，只接受本次修复及红绿证据，不代替整仓架构验收。
证据在 `external-architecture/spawn-argument/`，独审报告为
`go/v32-dependency-review/handles-binding-review/spawn-argument-review.md`。

当前 runner SHA-256 为
`8977be35e053f4e627bd60f1ee72aa41ef74fc185291b28b7c6b2884dab5295d`，
长度为 429,651,456 字节；`build.json` SHA-256 为
`3e5e0970c59209439a5bf08888f7f8381a593df9bc94800946f53072b427520d`，
长度为 253,326 字节。仅重编 `pass_parallel.c` 和 `test_compiler_pipeline.c`
两个对象，复用 636 个对象，仍绑定全部 467 个 C 源、5 个支持输入和 638 个
对象；完整传递工具链未证明。此前 Go 生命周期证据属于历史 `84fbced4…7b38`
runner；当前程序的独立补验见上文“当前程序的 Go 生命周期补验”。

## 当前程序的整仓矩阵

最终 `8977be35…ab5295d` runner 在 `external-architecture/whole/next-5/`
完成缺工具对照、串行、4 workers 并行、同库重复和 forced spill。缺工具库与
旧原生库的六组双向 EXCEPT 全零、八组完整摘要相等，没有增加属性例外。
真实降级 metadata 保留：Go 为 `helper_spawn_failed`、5,610 files / 0 sites，
TS 为 `exit_nonzero`、1,459 files / 0 sites。仅这份已完成对照的新缺工具库按
精确绑定退休，其审计、metadata 和原始日志保留，旧原生库未删。

串行、并行和 spill 的三组两两比较均为六组双向 EXCEPT 全零、八组完整摘要
相等，repeat 与初始并行的八节也全部相等。结果包含 95,881 个节点、
561,869 条边和 718,341 个调用站点。源码快照仍为 8,680 个文件、
143,926,547 字节，输入未缩减。Go 保留 218 个 variants，其中 94 complete、
36 failed、88 pending，472 个文件具有权威，消费 35,587 个站点；TS 保留
1,459 roots 和 2,056 个局部站点。两种语言仍为 partial。

| next-5 运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值 commit 字节 |
| --- | ---: | ---: | ---: |
| 缺工具串行 | 120.422 | 116.516 | 1,508,790,272 |
| combined seq | 163.347 | 169.078 | 2,758,475,776 |
| combined par | 89.100 | 160.453 | 2,820,173,824 |
| combined same-DB repeat | 118.368 | 192.781 | 2,755,080,192 |
| combined spill | 89.129 | 163.109 | 2,379,735,040 |

五轮均 exit 0、无 timeout、结束时活动进程为零。固定 6 GiB 聚合 Job commit
限额和 flags `0x2200` 在 resume 前及结束后回读通过。成本包含 helper 子进程；
commit 不是 RSS，20 ms 工作集采样依次有 1、4、5、15、4 次读取失败，短峰
可能遗漏，同机单次结果不构成普遍性能承诺。

repeat 实际从 `incremental_manifest` 转为 full，原因是
`typescript_compiler_context_changed`，不是 NOOP。fresh facts 目录由 0 增至
95 个文件，repeat 前后均为 95 个且原始字节相同；这不能改写本轮原生执行的
full 路径，也不能晋升为当前 runner 的 Go 依赖变更隔离实测。源码、Git 和
module cache 前后稳定，但 build cache 内容发生变化，没有声称所有缓存不变。

`missing.audit.json` SHA-256 为
`35d2d20755a607d1a6e3eb1aab76d859e15a2cf350b9f33978f4b3f9a62b9ee7`。
`modes.audit.json` 为 7,229,851 字节，SHA-256 为
`7d464f43cf8262054ed8f7b13ce7f7871e01dd74a92c5e138ffb528bc6fa53a8`，
其 6 个总门全部通过。

架构机器审计的 11 个门全部通过。seq、par 和 spill 各新增 71 条完整边：
22 CALLS、1 HTTP_CALLS、41 SPAWNS、7 TESTS；新增 23 个 Route 和 1 个 git
Process，无删除边或节点。完整 call_sites 及非架构 CALLS 的双向差均为零，
4 份数据库的原始字节摘要在审计前后不变，12 个 sidecar 均不存在。
报告 `architecture-1794458270208864000.json` 为 649,354 字节，SHA-256 为
`4fb5b715eece89346cfd8b8119e80f64a23f7374621860b2957f9d15c36f02b9`。

root 已逐条读取全部新增边的完整属性、24 个节点、41 个 SPAWNS 的源码行及
33 个 raw sites，接受本次有界语义增量。41 个 SPAWNS 中，12 个静态程序为
git 5、cmd 2、sh 3、plutil 1、ps 1，其余 29 个保持 `<dynamic>`；后续参数中的
literal 不充当程序名。唯一新增静态 HTTP URL 为 `https://models.dev/api.json`。
next-3 的 3 条错误动态 HTTP 目标已消失，原 5 条 HANDLES 不变，争议 7 条回调
仍未生成。路由注册的 CALLS 和 TESTS 获接受，不据此证明 handler 参数绑定。

人工记录 `architecture-next5-manual-accepted.md` 为 4,276 字节，SHA-256 为
`2b35b33b8f3eb43e7e741cfbec3751f316ec74f1255f281a20dd15221c9c7e40`。
最终 `acceptance.json` 为 8,192 字节，SHA-256 为
`da46e0d78afafa1716b87654fd399ea1a8235bf1aa6c13e4a8434549cb783a65`，
接受当前 runner 和本次有界源码、测试修改；未执行目标代码，完整第三阶段验收
仍为 false。本批清理最终状态已由独立只读验证确认，原清理脚本的后置失败
仍原样保留，详见后文清理记录。

## 全量类型容量观测

使用默认 Node v26.13.0 x64 和真实 TypeScript 5.9.3 做了一次有界 census。
完整 Program 包含全部 1,459 个 roots、1,517 个 SourceFile；17 条原诊断完整保留。
私有入口只为观测绕过 rich admission，不发布 facts、cache 或数据库，
也不改变生产的 20,000 个类型/签名、100,000 个站点和 32 MiB 限额。

实验把累计类型/签名限额设为 250,000，仍在完成 71 个文件后拒绝第 250,001 个
身份（Signature，depth 7），当前文件为
`internal/gui/assets/plugins/routing/client.js`。拒绝时已有 15,359 个符号、
41,895 个 raw sites，尚未完成最终跨 context 合并或逐行序列化。因此这些是失败
前的计数，不能外推整仓总量、输出大小或完整收益。

外层 Job 为固定 6 GiB 总 commit、300 秒；Worker oldgen 为 4,096 MiB。
实际 wall 67.090 秒、全树 CPU 70.094 秒，Job 峰值 commit 为 1,753,264,128
字节。限额在启动前和结束后均回读为 6,442,450,944 字节、flags `0x2200`，
无超时，活动进程归零。退出码 1 正确传回包装脚本；失败原因为身份配额，
没有触及本次 Job 内存硬限额。commit 不是 RSS，phase 内存也不是峰值证明。

145 个绑定输入、8,680 个快照文件及全部 roots 的长度与 SHA 在前后均一致。
原始 diagnostics、phase、终端结果和物理摘要流保留在
`.tmp-compiler-rollout/ts/export-scope/full-census/`，独立审阅在相邻
`full-census-review/`。本次 `census_complete`、authority、acceptance 和
complete 均为 false，摘要流为空且标记 partial；没有抬预算补跑。

该观测排除了把单一大数组额度略微提高作为整仓方案。下一步须在保持完整 checker
身份、minimum-depth 和共识的前提下，落实原生消费者能验证的分单元协议及累计
资源边界；只在 producer 拆数组、逐文件重置 ID 或按 shape 合并均不能满足契约。
真实宿主闭合和诊断准入仍是独立未决项。

## TS partial 未变复用

原生 runner 在成功解析并重新绑定 TS lexical partial 后，保存版本为 1 的完整
事实 SHA-256。摘要覆盖 context、diagnostics、files、packages、symbols、sites
及局部证明，排除顶层 cache 观测字段；JSON 顺序变化会保守重建。
新旧完整语义 manifest、generation、索引格式和 doc-links 均有效时，再重新运行
helper 并比较 schema、kind、profile、reason、coverage、counts、context、
cache key 和事实摘要，完全一致才允许 live NOOP。缺少摘要的旧库先 full 一次。
TS 发生变化时的 planner 和 Go partial 仍保持原有 full 路径。

helper 的 runtime 身份新增 Node 可执行文件规范路径、文件 SHA、`execArgv` 和
`NODE_OPTIONS`，纳入缓存键并在分析后复验。可执行文件按 64 KiB 分块读取，
不为每个 Program 重复保存副本。DLL、预加载文件内容和运行时传递闭包仍未全绑定，
不能将本次身份契约称作完整运行环境证明。

本轮统一编译并链接 467 个 C 单元；facts、runner、projection 和 pipeline 四组
测试共 75 项通过，1 项因 Windows symlink 权限跳过。新增公共入口断言验证
partial 重复走 NOOP，数据库字节和 generation 不变；证据、诊断、profile、旧库
缺少摘要及非 TS 源码变化均 full。helper 自检另验证同版本的 executable 路径、
内容、启动参数或 `NODE_OPTIONS` 改变不能复用缓存，分析期间变化会清空事实。

固定 Magpie 快照在生产预算下的 native fresh/repeat 均成功，保留 718,341 个站点、
1,459 个 TS roots、2,056 个局部候选和 17 条诊断。repeat 明确记录
`incremental.noop reason=semantic_manifest_equal generation=live`，数据库
1,043,267,584 字节的 SHA-256 在前后均为
`242001e3ecb92a579898f4ccd66c31dcac390516a2ed0322f5c677252c8f66b0`。
与此前已封存的整仓 partial 库比较，raw manifest、节点身份、边分组、
含 site_index 的全部站点、逐文件摘要及源码 SHA/flags 六组双向差均为零。
最终库仍有 95,883 个节点和 562,138 条边；日志中的 95,850/562,106 是写库前
buffer 计数，另有 `::missed` 派生覆盖图的 33 个节点及 32 条边在持久化时补入。

| 本轮整仓运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值 commit 字节 |
| --- | ---: | ---: | ---: |
| Fresh | 60.539 | 126.094 | 1,784,311,808 |
| Live NOOP | 12.332 | 9.359 | 173,539,328 |

两轮均无超时、活动进程归零，绑定输入及完整快照前后不变。使用既有
Node v22.23.4 ia32 验收 profile 和真实 TS 5.9.3；未改变默认 Node 选择，
不能用这组 NOOP 结果补齐上面的 x64 full-type 容量失败。单机单次实测只说明
此固定输入的行为与成本，不承诺普遍加速比。证据在 `export-scope/partial-noop/`。

## 当前 TS schema 2 交付

helper 1.1.0 的 `typescript_local_target_index` / `lexical_target_v1`
保留 1,459 个 JS/TS roots，以及完整 Program 的 17 条真实错误。没有加类型桩、
关闭诊断或切小项目。所有 257,642 个 call/new 表达式计入 observed_calls，
只导出 2,056 个已证明的局部直接调用、628 个符号，类型数组为空。

候选仅限模块中函数正文内的私有 FunctionDeclaration；唯一绑定、没有写入，
且每个实际加载该源码的 Program 都给出同一证明时才能接受。参数初始值、
ambient/namespace、同名绑定、解构与循环写入、更新、eval、with、转义标识符、
隐式 arguments 和声明文件均保守拒绝。native 按原始 SHA、声明、callee、
occurrence 和正文 span 独立扫描语法树；Program/module/checker 和项目全集仍是
固定 producer 的信任边界，native 不是第二套 TypeScript checker。

JS 源码使用 JavaScript grammar；修复相邻 `using.property` 被误当资源声明的
问题，同时保留真正资源声明和有错误语法树的拒绝。点号前含空白或注释仍是该
grammar 的限制。扫描限每源 8 MiB、累计 64 MiB、8,388,608 个访问节点及
4,096 层遍历；这些不是 Tree-sitter 的分配硬上限，也不是 parse deadline。

partial 不 enrich registry，不发布 rich 成功缓存。native NOOP 须通过上面的
整仓相等及完整证据复验，单独的 partial 状态或 helper 缓存命中不足以放行。
有真实错误的项目现在可保存独立 `lexical-project-*` 快照；复用仍返回 partial、
完整诊断和空类型表。快照保存合并前的单项目票，每次按全部适用上下文重新共识，
并验证原 inputs、正负 probes、admissions 和累计预算。发现 partial 时，命中
rich 缓存的健康项目仍在原共享 deadline/预算下重建 Program，补齐局部证明并
如实计入重建；此前一冷一热项目会漏票的反例已回归。完整项目的正常热缓存路径
保留。helper 临时传输移出项目根目录，清理后再次 rebind，避免自己的
include/目录观测被临时文件污染。

## TS 整仓收益

同源码原生与 TS 增强库均保留 7,421 个文件、718,341 个调用及引用站点，
其中 7,459 个为引用。逐站身份包含 site_index，完整库存双向差为零；
全部源码 SHA、节点身份和 file flags 保持一致。没有 `.tmp-rebase-*` 路径
或不存在的内部目标。

| 站点变化 | 数量 |
| --- | ---: |
| 原有正确内部目标保持 | 2,012 |
| 从 unclassified 新增确定内部目标 | 31 |
| 其中递归调用，按原规则省略 self CALLS | 28 |
| 其中 registry.draw 的 from/set 调用站点 | 3 |
| 严格拒绝的歧义或缺失声明 | 13 |
| 拒绝中撤回旧内部站点/边 | 7 |

2,043 个具有唯一精确声明的候选逐项落为正确内部目标，剩余 13 个明确 unresolved；
没有目标重定向或候选外调用语义变化。3 个不同目标站点新增 2 对 CALLS，
同时撤回 7 对旧 CALLS，CALLS 总数 119,257 → 119,252。另有
SEMANTICALLY_RELATED 撤 12、增 20，单列为全局语料变化，不计调用收益。
最终 internal 182,364、external 301,736、dynamic 66,782、unresolved
129,812、unclassified 30,188，引用另计。

整仓审计曾发现 3 个 semantic-only 调用在覆盖旧事实后消失；现先补调用载体，
保留原 caller、源码 leaf 和 span，再统一覆盖，重复应用不重复记录。28 个已证明
递归调用另存 `compiler_self` 分类证据，不伪造 calls_emitted 或 self 边。
这两类反例先在旧实现失败，再通过最小回归和整仓逐项审计。

## TS 一致性与成本

最终 seq、par、forced spill 的 raw manifest、节点身份、边分组、站点语义
（含 site_index）、逐文件摘要及 file flags 六组双向差均为零。缺工具运行与
同版原生基线同样严格等价。已有库 partial 重跑明确经
`typescript_compiler_context_changed` 强制 full，新 generation 与 fresh-full
的六组输出完全一致，未走 NOOP。无 helper 原生 v2/v3 六组也完全一致。

| 最终运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值提交字节 |
| --- | ---: | ---: | ---: |
| TS producer 冷运行 | 11.144 | 13.828 | 612,175,872 |
| TS producer 再次运行 | 11.236 | 14.734 | 623,177,728 |
| 原生 par | 46.810 | 108.594 | 1,776,680,960 |
| TS seq | 130.762 | 140.375 | 1,906,892,800 |
| TS par | 59.864 | 126.109 | 1,788,248,064 |
| TS forced spill | 61.181 | 128.047 | 1,488,732,160 |
| TS partial existing-DB repeat | 78.343 | 149.719 | 1,781,669,888 |
| TS 工具缺失 par | 48.274 | 109.672 | 1,771,827,200 |

producer 两次原始 JSON 均为 3,097,872 字节，SHA-256 相同；两次 cache.hit
均为 false，只证明重建一致。独立封存 producer 的 max_files/budget 为
5,000/28,000 ms，native 整仓调用为 50,000/30,000 ms，analysis 和缓存键
相应不同；其余真实源码、tool、options 和 helper 上下文一致，没有声称全文上下文
或快照复用。使用验明身份的 Node v22.23.4 ia32，默认 Node 选择没有改变。
上述是同机单次观测，包含并行验收负载；Job commit 不是 RSS，不据此声明加速比。

全部 Job 正常退出、无 timeout、活动进程归零。当前 native 73 项通过，
1 项因 Windows symlink 权限跳过；摘要与 v31→v32 迁移另有 5 项通过。
TS self-test 完整通过，局部 collector 的 88 个真实 TS 用例通过；独立 UBSan
facts 48 项通过、1 项同类跳过。最终真实小集成 normal/真正 warm/晚变 candidate/
目录 entries/junction 共 5 项通过；warm 两侧真命中，晚变化撤销编译器边并保留
原生调用。已有 `new Date()` 原生库存缺口仍保留，不能把夹具计数当全语言完备证明。

最终 467 个 C 源及共享版本/证据头统一重编；构建记录绑定输入和对象，但不是
完整传递工具链可复现证明。项目 Makefile 的正式程序构建及 `--version` 通过，
链接器既有重复 CRT 符号警告保留在日志中。

```text
runner: c0d0db339e06839182144f07801bb6f0c7ce93628839a1b335d9a93adc797d97
main:   ea884142f75e33f5e83165ee6a3c8f567830b193044660bce6aea66494bde650
prod:   47908e3ee7fb14d64c94ccdd88de3822fbf047f0a89af64e15a3aeca9ad447f4
```

证据在 `.tmp-compiler-rollout/ts/local-target-integration/` 的 `sealed-v3/`、
`final/*v3*.audit.json` 和 native 测试日志；真实小集成在
`local-target-real-review/attempt-03/`。失败 v2 证据保留，未被最终结果覆盖。
下面 Go 细节是此前语义版本 31 的已提交验收，当前版共享路径回归另列。

## TS 依赖变更与恢复补验

在独立目录复制 TypeScript 5.9.3 的 113 个实际工具文件，共 19,119,252 字节；
原安装、Magpie 和固定源码副本保持只读。唯一变更是在私有
`lib/lib.es2022.d.ts` 末尾追加 35 字节注释，1,108 → 1,143 字节，最后精确
恢复。完整源码副本的 8,680 个文件、143,926,547 字节和 1,459 个 roots
在各次运行前后逐项保持一致，没有执行目标源码、测试或扩展。

producer 冷运行、再次运行、依赖变更、变更后重复、恢复共五次通过 15 项审计。
冷/再次/恢复的原始 facts SHA 相同，变更/重复的原始 facts SHA 相同；
两态仅有 6 个依赖派生字段变化，站点、符号、诊断和词法证明不变。五次均为
partial、cache.hit=false、0 个项目复用、1 个项目重建，不称为真正热缓存。

native 基线、已有库依赖变更、相同变更 fresh-full、已有库恢复均通过整仓审计。
原始→变更、变更已有库→fresh、原始→恢复三组比较的 raw manifest、节点身份、
边分组、含 site_index 的完整站点、逐文件摘要及源码 SHA/flags 六组双向差为零。
每次保持 7,421 个调用文件、718,341 个站点及 7,459 个引用；原始 manifest
的口径为 7,454 个源码行和 3 个语义输入，不混用这些文件计数。

| 补验运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值提交字节 |
| --- | ---: | ---: | ---: |
| producer cold | 23.864 | 27.922 | 603,217,920 |
| producer again | 24.180 | 29.078 | 602,509,312 |
| producer changed | 24.444 | 29.078 | 600,309,760 |
| producer repeated | 22.889 | 28.750 | 600,199,168 |
| producer restored | 23.807 | 27.531 | 598,900,736 |
| native baseline | 100.877 | 210.656 | 1,773,535,232 |
| native changed-existing | 125.560 | 241.078 | 1,775,312,896 |
| native changed-fresh | 97.591 | 206.562 | 1,774,436,352 |
| native restored-existing | 125.175 | 239.281 | 1,789,030,400 |

native 固定 4 workers、600 秒外层 Job；所有运行退出 0、无 timeout、活动子进程
归零。两次已有库运行均明确记录 `typescript_compiler_context_changed` 并强制
full，generation 均更新；partial 原本就强制 full，不能把注释变化当作失效原因
的隔离因果证明。已有库后来用于恢复，历史 changed-existing SHA 不对应当前
existing 文件；封存时由独立 changed-fresh 对照变更态语义，原数据库随后按清理
计划删除，成对审计记录保留。

四次 native 运行各绑定相同 120 个输入，变化仅上述私有声明；最终恢复态逐项
匹配。native 缓存键按完整持久化 context 重算通过。producer 的
5,000 files / 28,000 ms 与 native 的 50,000 files / 30,000 ms 预算不同，
两者缓存键不要求相同。Job commit 不是 RSS；producer Job 包含 probe 校验，
native 的前后输入哈希在 Job 外。运行存在并行负载，不能推算加速比。
源码和 runner 对应既有 467 单元构建记录，本轮没有
生产代码变更，未重复编译；绑定仍不覆盖完整传递工具链。

证据在 `.tmp-compiler-rollout/ts/stage3-cost/`，producer 审计 15 项、native
最终封存 16 项全部通过。最终记录为 `native/final-audit-v2.json`；首版记录
保留，其 producer/native 校验计时的笼统表述已在 v2 修正。v2 SHA-256 为
`2801ed14668d43e26191e966f8a069f06e54c9b04b344aafcc8fa4cfb0d96da8`。

## TS partial 缓存真实复用

本节记录 runtime 身份及 native NOOP 改动前的已提交验收，原始摘要保持历史绑定；
本轮未变复用的生产行为和实测见本文开头。
上述五次均重建的结果是旧 helper 的封存基线。本轮 helper 仍为 1.1.0，源码
SHA-256 为 `e8260bd71a761b20002b8de99ec5ad362e0fa2b3f0fd9b958cf4c10aeeb7ec40`，
其身份继续进入完整 context 和缓存键；协议及 native 生产代码没有改变。
错误项目的 lexical 快照与 rich 快照使用独立文件名和精确 profile，必须保留
非空诊断、合法 observed-call 数及空 type 表，不能由缓存命中升级为完整项目。
缓存目录会污染已观测输入树时仍禁止写入。

完整 helper 自测通过，包括冷暖除缓存统计外全字段等价、checksum 合法但诊断
被清空时拒绝复用、源码/声明/缺失依赖出现时失效、修错后回到 rich 缓存。
混合四项目批次仅复用错误项目，重建三个健康项目，整体 hit=false，结果与冷态
及无缓存相等。两个单独合法的 maxSites=1 缓存在批次合并时超额，仍拒绝并清空
站点；没有逐项目重置全局预算。旧实现的失败断言、首轮 junction EPERM 和最终
提权成功日志分别保留，最后自测日志为 `partial-cache/green-4.log`。

新整仓 producer 再次完成冷、再次、依赖变更、变更后重复和恢复五阶段。
完整 8,680 文件/143,926,547 字节及 1,459 roots 前后逐项不变，每次
1,517 Program sources、257,642 observed calls、2,056 sites、628 symbols、
0 types 和 17 条诊断。依赖仍只对独立 TypeScript 副本追加同一 35 字节注释，
最后精确恢复；原工具及 Magpie 输入保持只读。

| 新 producer 运行 | Job 秒 | 全树 CPU 秒 | Job 峰值提交字节 | 复用/重建项目 |
| --- | ---: | ---: | ---: | ---: |
| cold | 12.641 | 16.188 | 616,022,016 | 0/1 |
| again | 6.836 | 7.125 | 108,994,560 | 1/0 |
| changed | 12.891 | 16.875 | 613,425,152 | 0/1 |
| repeated | 6.882 | 7.141 | 109,883,392 | 1/0 |
| restored | 12.785 | 15.922 | 614,543,360 | 0/1 |

17 项审计全部通过。冷/再次与变更/重复除四类缓存命中统计外全字段相等，
冷/恢复的原始 facts SHA 相等；依赖变更仅有原来的 6 个依赖及派生字段变化。
全部站点、符号、证明及诊断字段和顺序与旧 sealed-v3 payload 严格相等。
最终仅产生一个明确标记的 lexical 快照，没有发布 rich 成功证书。
所有进程退出 0、无 timeout 和残留；Worker old-generation 512 MiB、
compute 28 秒、parent 29 秒、Job 30 秒不变。Job 包含前后完整源码/工具校验，
存在同机并行负载，不能推算普遍加速比；commit 不是 RSS，20 ms 工作集采样
另有 3 次读取失败。证据在 `partial-cache/producer/audit.json`。

真实 native 小夹具使用同一数据库做 cold、warm、源码变更和声明依赖变更，
四次均正常退出。helper 命中序列为 `[false]`、`[true,true]`、
`[false,true]`、`[false,true]`；cold/warm 除缓存统计外完整 facts 相等。
源码重赋值撤销不可变局部证明和旧编译器边，两条原 native 调用记录保留；
仅改声明注释使 dependency hash 和 key 改变，源码、站点和诊断不变。
三次已有库运行均明确 force_full，四次 generation/store 身份各不相同，
因此没有把 helper 命中称作 native NOOP。registry 限制核对现有 C 门及
types=[]，没有新增运行时内存探针。`partial-cache/native/seal.json` 绑定
60 项产物，SHA-256 为
`ab6b03a7e967915558abc354b1ebebe42bd1723d8f5a7b613ccf54ba67c08dc5`。

整仓 native 随后在完整固定副本上完成 cold 和同 DB repeat，使用原只读
TypeScript 安装、4 workers 及原有 native/helper 预算。真实 helper manifest
两轮完全相同，均有 1,459 roots；cold 命中为 `[false]`，repeat 两次实际调用
均为 `[true,true]`，复用 1、重建 0，完整 facts 除缓存统计外严格相等。
两轮各自的 15 项既有整仓门及完整站点校验通过；六类既有语义再加全部规范化
node/edge properties，共 655,984,400 字节解压语义流逐字节相等。保留
95,883 个节点、562,138 条边、718,341 个站点及 7,421 份摘要和 flags；
7,457 个 raw manifest 行含 7,454 个源码和 3 个语义输入，不混用文件口径。

| 整仓 native 运行 | Job 秒 | 全树 CPU 秒 | Job 峰值提交字节 |
| --- | ---: | ---: | ---: |
| cold | 60.656 | 126.703 | 1,773,064,192 |
| 同 DB repeat | 62.946 | 124.875 | 1,791,201,280 |

repeat 仍明确记录 force_full，并生成新的 generation/store，未走 NOOP。
因此接受的是整仓 helper 的真实 partial 缓存复用，没有观察到整轮耗时改善。
两轮正常退出、无 timeout 或残留，工作集采样分别有 2/6 次读取失败；
Job commit 不是 RSS。595 个工具/构建输入及完整 8,680 个源码文件前后不变，
根 .git 的 8,625 个元数据文件另行核对，不计入 source manifest/admission。
仅保留一份 1,042,874,368 字节数据库，两份压缩语义流各约 46.64 MB。
`partial-cache/whole-native/seal.json` 绑定 37 项证据，SHA-256 为
`e5970a7fd95d0e7b0de56b0cc0c87f478f203f7fdf30d74450718a139b6846f9`。
这些结果不验收 full types、callback、默认 x64 容量或完整第三阶段。

首轮整仓准备在启动 runner 前被校验器拒绝，原失败保留。随后复现为 PATH
切换 Python 实现导致路径分隔符不同；文件长度与 SHA 相同。固定原生 Python
绝对路径并绑定其二进制后通过，原 reference manifest 绑定仍保留，没有放宽
实际输入校验。失败当刻未记录 actual hash，不把它描述为已确认的文件变更。

## TS effects 与输出归属

2026-11-13 的离线规划保留完整 1,459 项 manifest 顺序，每项恰有一个
output owner；1,517 个历史观察源全部保留，其中 58 个仅作 context support。
已观察物理依赖和共享环境先于候选分组加入，得到 574 条关系和 1,102 个
候选组。两处 imported writer 都没有已解析物理端点，保留各自的 checker
身份拒绝；没有根据相同 `node:` 文本补造关系。

全部 owner 仍依赖一个完整观察上下文及共享拒绝组，6,740 条拒绝记录包含
6,694 条未解析 resolution、37 条 global/UMD、2 条动态源码、2 条 writer
身份和 5 条整体证明缺口。候选组均未获独立性认证，不能据此拆分 Program、
释放 AST 或声称内存节省。历史 helper 与当前 helper 身份分别封存，没有把
旧观察重标为当前完整扫描，也没有新运行 Program、checker 或目标代码。

6 个纯数据向量的 18 项检查通过，含删除 writer、shared、package、ambient、
support、alias refusal 和重复 owner 的反例。独立核验器直接从原 gzip、
effects 与 manifest 重算精确集合、位置、owner、support、连通分组及摘要，
没有调用规划器自证。self-test / 单次真实数据变换分别为 0.116 / 0.336 s，
exit 0、无残留，维持 30 s、512 MiB old-generation 和单产物 32 MiB 上限；
外层 Job commit 为 6 GiB，不能解释为 RSS 上界。调用参数有明确标注为事后
补记的记录，其他环境未完整封存，不声称完全可重放环境。

证据见 `.tmp-compiler-rollout/ts/context-catalog/effect-ownership/attempt-1/`。
本单元仅验收离线归属与拒绝契约；真实宿主、完整诊断、checker 非干扰、
完整类型/回调、容量及 native 事实接入仍未验收，完整第三阶段保持 false。

随后在私有副本中保留同一个完整 Program、1,459 roots、原选项和 17 条诊断，
尝试直接记录真实 SourceFile、Symbol、alias chain 和受支持的 writer 闭包。
新增 relation 账本同时计算 occurrence 和闭包链接，保持 20,000 身份、
100,000 额外关系、实际 JSON 32 MiB、512 MiB old-generation 及外层
30 s / 6 GiB Job commit。没有递归类型导出、缓存写入或 native 发布。

准备和反例测试通过：一个真实 toy Program 的 11 项检查、8 类破坏反例全部
通过，包含同名不同 Symbol、缺失 support writer 和断裂 alias chain。
完整输入的真实运行在 12.0147944 s、Job 峰值 commit 658,227,200 B 时因
`Live checker Symbol identity mismatch` 拒收，exit 1、无 timeout 或残留进程。
原 helper 捕获该错误并返回 schema 1 error，外层再次拒绝，未生成 real seal。
该轮没有记录具体 Symbol，不能以同形声明合并身份，也不能把 toy 通过解释为整仓通过。

失败发生在后置快照复核之前；仅证明已执行完整 8,680 文件前检，不声称该轮
完成前后全树一致性验证。全部失败证据和静态、动态独审保留在
`.tmp-compiler-rollout/ts/checker-effects/attempt-1/`。该实验未进入生产。

随后另建只读身份诊断轮，保留原失败及全部输入。首例是
`routing/client.js` 的 `run.h += h + listGap`，relation 8,741、source 129。
捕获和复核均对属性名 `h` 调用 `getSymbolAtLocation`，两个对象具有
`Transient | Property` 标志和相同声明，但严格身份不等；后续有界探针持续
返回较晚对象。该首例排除了 writer Identifier 额外预查询的具体解释，仍未
证明哪次中间查询触发变化，也没有把共同声明视为身份等价。

诊断轮在 12.8946992 s、Job 峰值 commit 658,657,280 B 时正常结束，
无 timeout 或残留进程。完整 1,459 roots、17 条原诊断、8,680 文件前后逐项
哈希及 31 项绑定均核对；独审重新核对所有绑定和结果摘要。证据见
`ts/checker-effects/diagnostic-1/`，结果明确为 `accepted:false`，未生成
checker/effects 验收 seal，未改变原时间、身份、关系、字节及内存预算。

独立的真实 checker 用例随后复现了查询顺序问题：先取 Symbol 再取类型，
会把原对象替换为另一对象；先取类型再绑定 Symbol，则在两轮后续全 AST
查询中保持严格身份。共同 root 仅作为来源观察，未用于合并；同名异声明的
roots 不相交，union 属性保留两个实际 root。该用例使用明确的 noLib 虚拟
宿主，不代替真实 Program 验收。

新建的 `ts/checker-effects/attempt-2/` 在捕获和复核中统一先查询类型，再
记录 Symbol；Identifier writer 两侧都直接使用 `resolveName`。原有严格
对象相等、全部 occurrence、alias 链和闭包重算断言保持不变，没有按名称、
声明或 root 合并身份。原 toy 的 11 项检查和 8 类破坏反例、上述查询顺序
用例均通过。

完整输入随后通过该私有契约：同一个 Program 保留 1,459 roots、1,459 owners、
1,517 个实际 sources（58 个 context-only）和精确的 17 条原诊断。
13,304 个 Symbol、29,334 条关系全部通过严格复核；其中 22,016 条 writer、
232 条 binding read、7,081 条字面量模块引用和 5 条非字面量
`dynamic_module` 关系。
232 条 reader 闭包只产生 1 条直接 writer 链接，累计 relation units 为
29,335；这些范围不构成完整间接 effects 证明。真实遍历还观察到
3,063,564 个 AST 节点及全部 257,642 个 call/new，未删减输出 owner。

真实运行耗时 14.7348079 s，Job 峰值 commit 为 695,480,320 B，实际结果
15,492,298 B；exit 0、无 timeout 或残留进程，完整 8,680 文件前后哈希及
33 项绑定保持一致。源码独审在执行后完成，不倒填预运行批准；执行另经
独立审阅。live verifier 是同作者的独立重遍历，不称作独立编译器目标证明。
该单元仅验收真实 membership 和严格 Symbol 身份；authority、effects
completeness、语义非干扰、rich/native 发布及完整第三阶段仍为 false。
它不改变生产 helper、缓存、原生事实或原始失败记录。

## TS 诊断和类型分片边界

17 条诊断均有真实源位置，冻结副本没有漏读的现成 tsconfig/jsconfig 或声明文件。
其中 7 条模块缺失、5 条宿主 API/属性、4 条局部对象形状错误、1 条原始
`__MAGPIE__` 模板占位。实际 Pi/Bun 安装和生成合同已沿源码核对；工具自身的
Node types 和 DOM lib 不属于目标环境，不能直接注入或清除诊断。

冻结 Pi lock 的 ai/coding-agent/tui 1.2.0 及 @types/node 26.6.5 原始包已经
取得。四包 registry SRI、lock SRI 和 tar SHA-512 三方一致；安全提取的
585 份声明静态语法诊断为零，实际 providers/all、Pi/TUI API 与 Node 宿主
声明均存在。全部声明清单有 12 个未物化的 npm 引用包；这不是实际入口的
递归依赖闭包。声明存在性不计为诊断修复，没有创建目标 Program/checker。

随后以 TypeScript 5.9.3 标准 resolver 对四包归档建立只读虚拟文件系统，
只暴露声明、JSON、原始 A/B 源码、真实包清单及编译器 lib，不回退本机
node_modules。B 沿测试安装合同放在锁定 plugins 祖先下，保留真实
`type:module`；A 仅作同锁版本的反事实入口探针，其实际部署归属仍未证明。
`types:[]`、ES2022 和 NodeNext 等 sealed 选项保持一致。

仅四包阶段，从 A 可达 70 份声明，从 B 及两者并集可达 264 份：pi-ai 103、
coding-agent 123、tui 38。下一前沿为 9 个精确锁版本的包、67 处引用，
逐处保留 root 到缺失引用的完整链及 SRI；此前全量清单中的 jiti、
photon-node、undici-types 尚未在这份已物化可达图上出现。缺失包可能继续
引入新依赖，9 个不是最终安装总数。

Pi 的三个 B 入口与 A 的 providers/all 均解析到真实 d.ts，仅证明这四条原
2307 的条件化类型入口；没有重跑或删除诊断。42 个相对 JSON 成员均在原包，
默认 `resolveJsonModule:false` 阻止解析，单独标记的开启选项探针可达全部
42 个成员；没有更改 sealed 配置。该阶段的可达声明不引入 @types/node，
三个 node: 导入及库内 events/path 仍未绑定，URL、queueMicrotask、
structuredClone、process 的宿主全局仍未引入。真实 loader、完整闭包及
同 roots 的 Program 分析继续开放。

9 项最小自检通过，130 个输入前后摘要一致；没有执行安装器、lifecycle、
包 JS 或 Magpie，也没有落盘展开包。首版误分 bare events/path 的记录保留，
第二版以 Node ambient 目录作分类，未把它当作可达种子。证据在
`stage3-diagnostics/host-closure/attempt-2/`，8 项产物封存 SHA-256 为
`b27df971b2069374219ab57f854105a18a225f7d0510a60a3c632f45fcee0ece`。

沿实际前沿又以 9 + 1 + 3 + 1 四批取得 14 个锁定包，共 7,027,734 字节；
各包 registry、lock 与归档 SRI 均相等，白名单合计 18 包，没有展开包文件。
最终 A 可达 1,039 份声明，B 及并集可达 1,268 份。真实引用链为 Pi 的 Google
声明 → genai → google-auth-library → gaxios → undici-types/cookies.d.ts:1
的 `reference types="node"` → @types/node/index.d.ts。`types:[]` 保持原样，
Node 由真实 triple-reference 引入，目录中的可用声明仍未用作可达种子。

逐边证明记录原归档成员、源和目标 SHA、UTF16／UTF8 span；排除带相邻
ignore/expect-error 指令的边后，A 仍有 11 边路径、B 有 9 边路径到 Node
index，并各自到达 process、URL、queueMicrotask、structuredClone 的
6 处全局声明。B 原三个 node: 导入具有可达 ambient 声明，图内共 373 处此类
分类。这仍是声明引用证明，未证明 process.env 的 checker 绑定、真实 loader、
完整 Program 通过或旧 17 条诊断消除。

最终 5,997 条边全部保留，其中 159 条失败边为 42 处默认选项阻止的现有 JSON、
1 处无精确锁版本／SRI 的 Google 可选 MCP peer、116 处带相邻 ignore 的兼容
引用。相邻指令只作上下文记录，没有抹去失败边或证明 checker 接受；没有猜版本
补可选 peer。已无不带相邻指令且有精确锁身份的新 npm 前沿，停止继续下载。
10 项自检、193 个输入前后摘要及封存后复验通过，没有创建宿主 Program/checker。

中间探针的目录尾斜杠规范化曾使三个 Google-auth 相对目录引用误报缺失；
保留原失败，加入 CJS 目录解析自检后另版修正。静态扫描私有上限在遍历前
记录为 5,000 文件／30,000 边／500,000 trace 行，生产预算不变。最终证据在
`host-closure/frontier-2/attempt-4/`，10 项产物封存 SHA-256 为
`927ec2dac480b60ae991f2405947623ee3f4f076ae990df3ff1d43d297daf5d4`。

真实锁版本的 loader 静态调用链另已补齐：B 的 Go/Bun host 经 plugin/pi.js、
coding-agent 的 discover/load 到 createJiti。coding-agent 1.2.0 区分 embedded
binary、TS source runtime 和 built-JS 三个分支；三者均设置 moduleCache=false，
但仍有 loader 自身的 factory cache。built-JS 的 pi-ai root alias 指向
compat，providers/all 使用独立较长 alias；不能把它们视为同一入口。

锁定 jiti 2.7.0 默认 tryNative 来自 JITI_TRY_NATIVE 或 Bun global，built-JS
分支没有显式覆盖。普通 Bun 可先原生 import extension，失败才进入转换路径；
若原生加载成功，嵌套导入由宿主处理，不能断言 B 必经 compat alias。
Jiti 自身异步解析先 node/import 后 node/require，同步次序相反，仍有 native
require 和扩展名/index fallback。这些是包源码条件，尚未观察真实运行分支。
归档、registry 和 lock 均为 2.7.0，归档内部 debug/cache 标签 rE 为 2.6.1，
两种身份原样记录，没有猜测原因或混用版本。

13 项静态断言、3 项自检、46 个精确 source spans 和 31 个前后输入绑定通过；
封存后主代理另核对全部 31 个输入和 14 个产物摘要。没有执行 Magpie、Bun、
扩展、包 JS、转换器、安装器、lifecycle、目标测试或 Program/checker。
因此既有 18 包 NodeNext 声明图继续只是条件入口证据，A 实际部署、B 原生加载
成败、实际包路径、全局绑定及旧 17 条诊断均未验收。证据在
`stage3-diagnostics/loader-proof/`，封存 SHA-256 为
`22d7e7f928c26804019bbbd68d06d843682b148f3bea4030c729b62fd57a84b6`，
authority/acceptance/complete/complete_host/runtime_branch_observed 均为 false。

18 包声明环境随后完成 A、B 和联合三个真实 Program/checker 静态探针。仍使用
上述条件部署，完整保留各自 roots、归档声明和真实 manifest，没有展开包、注入
类型桩、DOM 或回退本机 node_modules。ES2022、NodeNext、allowJs、
checkJs=false、types=[]、resolveJsonModule=false 和 noEmit 保持不变，
未设置 skipLibCheck。各场景均加载 59 份编译器 lib，没有 DOM。

| 条件场景 | Program 文件 | 归档声明 | 完整诊断 | 根文件诊断 |
| --- | ---: | ---: | ---: | ---: |
| A | 1,099 | 1,039 | 49 | 4 |
| B | 1,328 | 1,268 | 66 | 20 |
| A+B | 1,329 | 1,268 | 70 | 24 |

A 的 builtinProviders 实际绑定 providers/all.d.ts，推断返回 Provider[]；
B 的 6 条导入、11 个名字均有 checker 声明。URL、fetch、queueMicrotask、
structuredClone 和 process 绑定到真实 Node 声明；A 的 __MAGPIE__ 仍未绑定。
type-only 的 ExtensionAPI 在导入名字处的 getTypeAtLocation 原始 error-any
与 getDeclaredTypeOfSymbol 的非 any 接口类型分别保留，不混同两种 API。

完整 getPreEmitDiagnostics 没有过滤：每个场景保留 42 条 JSON 选项错误，
另有 MCP peer、RequestInfo、HeadersInit 等声明错误，B/联合还有
path.PlatformPath 错误。导入绑定成功不代表类型检查或宿主闭包通过，也没有
改变整仓 sealed 的 17 条诊断。A 实际部署和 B 真实 loader 分支继续开放。

7 项 toy 自检与 15 道封存门通过；主代理独立复核 201 项当前输入、39 项产物
摘要及三组完整诊断/选项。旧 closure 的 193 项输入中 192 项不变，唯一历史
main.mjs 绑定差异单列，当前 helper 独立绑定且没有被导入执行。整批 Windows
Job 20.045 秒、CPU 37.516 秒、峰值 commit 509,497,344 B，20 ms 工作集
采样峰值 529,522,688 B，读取失败 0 次；正常退出、无超时和残留。各 Worker
仍限 old-generation 512 MiB、compute 28 秒、父级 29 秒；不是 RSS 硬上限。
首轮在 Program 前的绑定校验失败保留。证据在
`stage3-diagnostics/conditional-checker/`，seal SHA-256 为
`520992bb812b8dad7b5adec8dbd6be1c58f1928f46230db30df7ce4768c2d8bc`。
authority/acceptance/complete_host/full_stage3_acceptance 仍为 false。

逐文件清空类型表的实验在真实小夹具失败：前一片引用的 Leaf 在后一文件以更浅
深度重新访问时需要补全；丢弃跨文件 identity/min-depth 会改变结果。保留同一
Program/checker 的追加 revision 实验通过：2,387 个 Type/Signature、
6 个符号和 10 个站点与同次完整 encoder 逐字段相等，含 2 个回调及 9 处零引用。
2,520 次 revision 使历史片可访问最终补全类型，12 类损坏/未封口/身份/引用
反例均拒绝。首轮仪器化初始化失败及其后唯一修正补跑分别保留。

生成端完成行逐出随后通过以历史原 encoder 输出为 oracle 的跨运行比较：
候选 Worker 不读取或保留旧
完整类型表，只在结束后的磁盘比较器显式配对两次 Program UUID。全部数字 ID、
顺序、context/source/package hashes 及每个字段严格相等，仍为 2,387 个类型／
签名、6 个符号、10 个站点，含 2 个回调和 9 处零引用。没有按 JSON 形状
合并身份或放宽字段。跨文件 Leaf 的 3 次修订、深度 4 → 2 和历史可达
1,711 个最终行均保持一致，同形 SameA/SameB 仍是不同 ID。

完成行追加写入后置空原槽；槽长度、实际 checker 对象到 ID 的映射和全局最小
深度继续保留。真实夹具记录 2,520 次逐出、133 次磁盘读回，同时活动行最多
10 个，结束时驻留类型行、活动行和完成行缓存均为 0。符号、站点、checker
及身份表仍在内存，这不是总内存或整仓容量改善的证明。真实夹具没有命中活动
重入；另一个无 checker 自检证明内层完成不提前发布、共享行及缺失字段、
零值和外层后续写入保留。

私有 ledger 的首次完成深度允许小于等于分配深度，后续必须严格变浅；这是
实验契约细化，没有更改生产协议。另用两个无 checker 的合成 ledger 验证
分配深度 4／首次修订 2 接受，首次修订 5 拒绝。物理 revision 日志为
1,527,026 字节，最终 latest-row facts 为 693,113 字节，两者分别受全局
32 MiB 限制，20,000 个共享 Type/Signature ID 等原预算不变。证据在
`semantic-stream-probe/producer-eviction/` 和 `producer-eviction-review/`；
私有返回位于 snapshot、consensus 和缓存发布之前，生产实现未接入。

完整 roots 的容量观测随后使用保留逐出逻辑的私有容量候选，明确使用
capacity-only 入口：保留错误 Program 的全部诊断，仅绕过 partial 词法路径，
不发布事实。1,459 roots 全部在同一 Program 中，实际 1,517 sources、
3,125,266 nodes；第 20,001 个新 Type/Signature 身份的分配申请被拒绝，身份为
`type:20001`、深度 6，当前遍历源码为 `.github/ui-preview/seed.mjs`。
不是内存超限、站点额度或 32 MiB 触发，也不能据此称整仓容量通过。

拒绝时已分配 20,000 个类型／签名、381 个符号、629 个站点；仅 3 个文件的
fragment 完成写入，其中 334 个符号、593 个站点。已逐出 24,717 次、读回
4,723 次，活动行最多 10 个；拒绝保留 6 个未完成活动行，没有补发或伪造
seal。日志 14,806,605 字节，5,713,358 字节仅为已完成类型行的最新 payload，
不含完整符号、站点或最终 facts wire。该日志不满足私有磁盘消费者的封口门，
生产消费者尚未接入该协议。

Job 17.902 秒、全树 CPU 22.984 秒、峰值 commit 631,169,024 字节；
20 ms 采样的进程 working-set 之和最大 649,404,416 字节，共享页可重复计数、
短峰可遗漏。无 timeout、RSS 读取失败或残留进程。512 MiB 仍仅限 Worker
old-generation，不能当作进程树 RSS 上限；没有同版未逐出整仓对照，不声明
内存节省。19 个输入及完整 8,680 个源码文件、143,926,547 字节前后 SHA
保持一致。运行后另绑定 sealed-v3/cold-facts.json，17 条诊断的全部 7 个字段
和数组顺序严格相等；该 baseline 为运行后追加的审计输入。证据在
`producer-eviction/capacity-2/`。
其 `evidence-seal.json` 绑定 33 项文件摘要，SHA-256 为
`8c683b484e0e2c4f05714bdaa810ad907675ee6c3e381939ec7366832c66ca89`，
`capacity_passed:false`；这是审计文件封存，类型 ledger 仍未封口。

首轮 `capacity-1` 在 Program 前退出 134，原始 Node `Realloc<char>`
断言及 Job 记录保留。独立后验发现新增预检错误地把根 `.git` 的 8,625 个
元数据文件算入源码清单；物理 17,305 项恰为 8,680 个源码加这些元数据，没有
其他差异。快照生成器先按 Git 源码清单复制、再初始化 Git，根 `.git` 从来
不是 manifest 的源码输入。巨型差异格式化导致原生分配失败是路径推断，原始
栈没有给出精确分配点。第二轮只修父进程预检，排除根 `.git` 并用计数及最多
8 条路径报告差异；helper、Worker 和全部预算保持原样，重新静态审计后仅运行
一次。第一轮失败未被覆盖或计作 Program 容量结果。

另一个 consumer-only 原型流式读取同一封存 ledger，内存索引仅保留标量身份、
深度及磁盘 offset，latest row 按 offset 读取；与同次 baseline 的
2,387/6/10 行逐字段相等，历史片可达的 1,711 个最终类型、2 个回调和 9 处
零引用保持一致。显式索引没有完整行数组或行缓存；这不证明 GC 生命周期或内存
伸缩。19 类反例按预期原因拒绝，其中类型额度只测越界 ID、符号/站点额度只测
seal counts，没有生成 20,001 个身份或 100,001 个站点。Job 2.429 秒，
峰值 commit 94,900,224 字节，RSS 有 2 次采样失败，不与含 checker 的运行比内存。

两 roots 的私有协议实验中，旧 revision 和 consumer-only 实验的生成端保留
完整表作为同次 oracle；新 producer 候选已逐出完成的类型行，仍保留 checker、
身份映射、符号和站点。没有端到端内存优化、native 投影或完整类型/回调容量
结论。当前全局 20,000 个类型身份、100,000 站点和 32 MiB 传输界限不变；
完整 roots 观测已确认类型额度拒绝；后续仍须明确分片预算和生产接入，不能按片重复使用
全局额度。磁盘消费者通过不能释放 Program/checker 自身的 AST 和内部缓存。
诊断证据见 `stage3-diagnostics/`，失败清表与成功 revision 证据见
`semantic-stream-probe/`。

## Registry 保留事实的所有权

`cbm_compiler_facts_merge_registry` 成功后，实际保留的 projected 类型、字符串
和 metadata 已归 registry arena 所有，facts 可先释放。原实现的整批生命周期
没有确认 UAF；此改动建立后续独立 unit 释放所需的契约。
每次 merge 用源指针 memo 共享副本，覆盖 16 个实际投影类型分支及静态 UNKNOWN，
包括回调、字段、embedded、alias、泛型约束和 receiver 参数名称。
native/fallback 的既有所有权、dispatch、深度截断和全局预算不变。

一个回归夹具覆盖新增函数、native UNKNOWN、不同 kind 和既有 FUNC 四条路径。
旧实现先在释放前的 arena 所有权断言失败，红测为 48 通过、1 失败、1 跳过；
新实现释放 facts 后继续读取深层类型与名称，四个 compiler suite 共 74 通过、
1 项因 Windows 符号链接权限跳过。全部 467 个 C 单元已编译并链接，该单元 runner
SHA-256 为 `9f0e4e9878b08e0f676bacfe9e313838e27e679adf7f604fa39cf3609f591f3f`。
本次复用既有 `-g/-O1` 构建配置，不是 UBSan 或完整传递工具链可复现证明。
原始构建及红绿日志保存在 `export-scope/ownership/`。

深复制会增加 registry arena 内存，memo 另有临时成本；本轮未测整仓额外驻留。
这不实现 output-scope 协议，也不证明整仓类型容量、完整宿主、实际 loader
或 native whole NOOP。完整 Program 的身份、minimum-depth、形状和总预算仍须
在 scope 序列化前统一冻结，不能按片重置。

## 当前 Go 共享路径回归

语义版本 32 使用此前验明身份的同一 Go helper 重跑完整输入：
5,610 个文件、218 个实际变体，94 complete、36 failed、88 unprocessed；
472 个文件权威、4,888 个受阻、250 个未选中，native 接受 35,587 个站点。
与已提交版本的 raw manifest、节点、边分组和 file flags 严格一致，没有新增
或撤回 Go CALLS。13 个站点、6 个文件摘要变为已证明的 `compiler_self`，
是本轮共享递归分类修复，已经逐项核对，不冒充原生 grammar 收益。

Go par 用时 90.167 秒、全树 CPU 275.297 秒、Job 峰值 commit
3,695,820,800 字节。失败依赖诊断和部分覆盖仍保留；此回归不重新声明此前
依赖变更/恢复实验已在新版重跑。

Go+TS forced spill 用时 98.342 秒、全树 CPU 178.484 秒、Job 峰值 commit
2,266,673,152 字节。双工具 snapshot 和组合审计的 12 项门全部通过：站点含
site_index、逐文件摘要、SHA/flags 及 CALLS 身份均严格等于按语言组合的单工具
结果，语言间没有事实污染。源码节点保持一致，完整节点集合与 Go-only 相同。
相对 TS-only 少的 25 个无源码 Route 和 1 个 git Process，名单与单开 Go 的
既有差异完全一致。Go context 仅有两次运行各自的精确 GOTMPDIR 不同，归一这
两个值后全文相等，其他环境字段不忽略。初版要求所有节点/临时目录相同的失败
报告独立保留，没有用规则校正冒充代码修复。

## 当前 Go schema 2 交付

Go helper 不再将所有包的局部类型和符号摊平成一个命名空间。完整索引保留全部
manifest、实际 package/test variant 成员和逐包状态；成功包引用独立事实片段，
失败、超预算、未处理及当前构建未选中的文件分别记录。一个文件只有全部实际
变体都成功，且对应站点证据一致时才采用编译器事实。缺失或冲突保持 unknown。

native 验证固定片段路径、原始字节长度和两层摘要、helper/包身份、局部引用、
成员关系、原始源码 SHA 及准确声明 span。不同包的类型不按 JSON 形状去重。
片段累计原始 JSON 仍限 32 MiB，累计变体站点限 262,144；投影 arena、类型和
符号表及所拥有的名称共享 64 MiB 预算。这些是各层预算，不是整体 RSS 上限。
schema 2 暂不全局 enrich registry，避免失败变体间接提供确定调用。

原始及恢复后的 Go 输入为 5,610 个文件、42,857,336 源码字节、218 个实际
包/测试变体。依赖变更实验保留完整清单，仅追加 35 字节。最终结果如下：

| 覆盖状态 | 数量 |
| --- | ---: |
| complete 包变体 | 94 |
| ill_typed 包变体 | 36 |
| 累计字节预算后 unprocessed 包变体 | 88 |
| 全部变体成功的权威文件 | 472 |
| 被不完整变体阻止的所选文件 | 4,888 |
| 当前构建/模式未选择文件 | 250 |
| 引用片段原始字节 | 33,388,947 |
| native 接受的去重事实站点 | 35,587 |

片段中的 49,015 行含变体重复，不是 35,587 个不同站点。helper 明确为 partial，
native 增量规划保守地完整重建；成功片段复用不等于 live NOOP。现有缺依赖和
混合 source/export 类型身份问题仍可能导致 ill_typed，没有伪造完整成功。

审计复现并修复了跨模式缓存问题：旧 schema 1 可容忍部分本地 import 检查失败，
其缓存曾能绕过 schema 2 的严格检查。递归包键现在绑定 schema；同二进制、
同源码下，schema 1 到 schema 2 的共享缓存与 schema 2 新缓存均重新检查，
一致返回 ill_typed、没有片段。真实离线反例已加入 helper 回归。

## 当前收益与撤回

与同源码原生基线的 7,421 个文件、718,341 个调用及引用站点逐项比较，
全部源码 SHA 和 7,459 个引用不变。没有 `.tmp-rebase-*` 路径或不存在的内部目标。

| 站点变化 | 数量 |
| --- | ---: |
| 新增精确内部目标 | 19 |
| 从未知类识别为外部 | 1,105 |
| 已有外部身份细化/变化 | 5,484 |
| 撤回旧内部目标 | 125 |
| 原外部转 unresolved | 26 |

19 个新增内部目标和 16 个内部转外部的目标均已逐项核对声明。125 个撤回中，
99 个是原图已有的声明身份碰撞，10 个是原先误当函数调用的类型转换，16 个是
纠正为外部实现。没有放宽 `decl_ambiguous` 来保留旧边；源码相同不表示旧目标正确。
身份碰撞覆盖平台/架构、Go/JS 以及 Function/JSON Module，仍待独立修复。

审计还发现 8 个内层调用的完整 span 恰等于外层 callee span。新增仅查完整
occurrence 的接口，恢复这些内层精确目标；通用 callee alias 查询仍保守拒绝冲突。
8 个站点对应 6 组 caller/target，新出现 5 条 CALLS、5 条 TESTS。另有 20 条旧、
30 条新 SEMANTICALLY_RELATED 边，其全局语料和向量传播证据已保留，不算调用收益。
外层无独立 raw occurrence 的提取缺口仍存在，未把外层函数值判为静态目标。

最终调用分类为 internal 182,234、external 302,829、dynamic 66,980、
unresolved 130,168、unclassified 28,671；引用另计。净内部数量下降不能直接
表示解析退步，外部分类增加也不能计为内部 CALLS 收益。

## 最终一致性与成本

最终 helper 冷、暖运行的完整清单、逐包状态和事实内容相同。暖运行复用全部
94 个成功片段，仍实际检查 128 个包，包括失败和最终未处理的依赖。首次 admitted
byte-budget 失败包需要检查和导出后才能判断尺寸，不宣称暖运行没有额外工作。

| 最终运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值提交字节 |
| --- | ---: | ---: | ---: |
| Go helper cold | 37.438 | 157.703 | 2,939,588,608 |
| Go helper hot | 24.293 | 31.797 | 1,915,109,376 |
| 整仓 Go seq | 158.992 | 191.406 | 2,790,232,064 |
| 整仓 Go par | 82.101 | 162.313 | 2,852,794,368 |
| 整仓 combined spill | 87.296 | 172.219 | 2,371,788,800 |
| helper 依赖变更 | 23.863 | 30.625 | 1,855,610,880 |
| helper 变更后 repeat | 26.504 | 33.125 | 1,913,880,576 |
| helper 源码恢复 | 23.375 | 29.578 | 2,035,544,064 |
| 现有库依赖变更 | 184.629 | 223.766 | 2,575,052,800 |
| 同变更源码 fresh-full | 152.867 | 183.125 | 2,669,633,536 |
| 现有库恢复原源码 | 184.391 | 225.234 | 2,665,271,296 |
| 双工具缺失 par | 57.496 | 132.609 | 1,763,561,472 |

冷运行使用事先不存在的独立 build/fact/temp 目录，仍复用已有模块下载缓存且全程
离线。CPU 和 Job 峰值包含完整后代进程，所有 Job 正常退出、无 timeout、活动
进程归零。采样工作集每 20 ms 请求一次，可能漏峰或重复计算共享页；不是提交内存。
这些是同机单次观察，存在其他验收负载，不据此计算受控加速比或跨平台预算。

最终 Go seq 与修复前 v31 Go 逐项严格等价；最终 par、combined spill 也与最终 seq
严格等价。比较包括原始 manifest、节点身份、全图边分组、调用站点语义及逐文件
call_summary，五组双向差均为零。最终依赖 existing-DB/fresh-full 以及原源码
seq/restored 的同样五组严格对照均通过。
TS 在 combined 中明确 degraded，不把此结果写成 TS 增强成功。
最终原生与双工具缺失的同样五组严格对照已通过，缺工具不复用成功事实。

依赖实验仅在源码快照末尾追加 35 字节注释，不执行目标代码。原有字节保持前缀，
完整 manifest 不变；实际 3 个成功包重建、91 个复用，随后重复输入 0 重建、
94 复用，恢复后也为 0 重建、94 复用。最终二进制的 4 个数据库完整节点、
边、站点（含 site_index）和摘要有序摘要相同；恢复后全部 7,421 个源码哈希、
5,610 个 Go 文件长度逐一匹配。原始文件字节完全恢复。注释可改变编译 export
摘要，不要求 dependencies_sha256 不变；失败包诊断键也可能随全局上下文改变。
native 最终 cache 记录 94 个复用，因为 partial 预检之后的 full 路径再次调用
helper；3/91 的实际重算由独立 direct 运行和全部包键/片段校验确认。

最终 native UBSan 单元/runner/projection 41 项通过。7 个 pipeline 用例均通过，
原批次因多选了错误 suite 下的迁移用例而退出 1；使用正确
`pipeline_semantic_manifest_repro` 选择器单独补验迁移用例，1 项通过、退出 0。
保留原失败日志。Go helper 最终 18 项通过、1 项 Windows 符号链接权限跳过，
vet 通过。native、Go、全部新增内部目标、撤回目标和嵌套调用均有独立审计。
正式程序使用原 Makefile 构建并通过 `--version` 启动。验收脚本并行导出曾因
共用临时文件名发生 WinError 32；改用按对照组合独立命名后，受影响对照重跑通过。

最终二进制 SHA-256：

```text
runner: 5c5fb6f5e3b7815c1dfea9aad025f2ca84eafc11bb7c26fda0a2237f9c9088e1
Go:     47689d269ba0719d3d88156adeae7d2477470131455bf4bb87a5c0b922598770
prod:   d3dd3618001c1db45f5fcf904128259f2be00fe95e820e01190d50d2a226f814
```

下面保留 schema 1 的原始容量、降级与成本对照，不能当作当前 schema 2 的覆盖结果。

## 同源码输入

重新运行原生索引，得到 7,421 个实际发现文件、718,341 个调用及引用站点。
逐文件验证磁盘原始 SHA、站点摘要和存储元数据，未发现未定位站点、临时根路径或
不存在的内部目标。26 个文件仍报告回调上下文预算限制；完整计数不代表解析完整。
这批站点分类与前次验收相同，但本轮重新生成了证据：

| 调用分类 | 站点数 |
| --- | ---: |
| internal_resolved | 182,340 |
| external_dependency | 301,736 |
| dynamic_callable | 66,782 |
| unresolved | 129,799 |
| unclassified | 30,225 |
| 引用，另计 | 7,459 |

helper 输入从实际 File 节点及原始源码生成，包含没有调用的源文件：

| 语言 | 文件 | 源码字节 |
| --- | ---: | ---: |
| Go | 5,610 | 42,857,336 |
| JS/TS | 1,459 | 20,522,917 |

JS/TS 包含 1,323 个 CJS、119 个 JS、15 个 MJS、2 个 TS。所有输入都没有生效的
tsconfig/jsconfig，按现有规则进入同一个 inferred Program；21 个文件有最近的
package 元数据，package 边界不能直接当作 TS 项目边界。被 discovery 排除的临时
目录及其配置不参与分析，也没有向 Node 文件无条件注入 DOM 或安装依赖。

为可逆的增量试验，在当前工作区复制原始 tracked/untracked 源码，保留跟踪成员及
当前文件字节；原 Magpie 文件未改。副本和原仓库的发现成员、SHA、全部站点及直接
调用、引用、导入、usage、路由关系一致。副本未复制 Git 历史，项目名也发生改变：
FILE_CHANGES_WITH/branch 关系以及把 QN 用作 token 的相似度关系存在差异。
这些差异保留报告，后续模式间的全图比较都使用同一个副本根目录。

## schema 1 容量对照

Go 使用已有 Go 1.27.3，禁用网络、工具链及模块下载、cgo，模块只读。
仅把已有模块 download 缓存复制到工作区的可写缓存，保留用户缓存。
56 项直接要求中，以下 8 个精确版本的源码、archive、mod 和 info 均不存在：

- `github.com/MoeForge/moejs@v0.1.0`
- `github.com/MoeForge/moego@v0.1.0-alpha.1`
- `github.com/dlclark/regexp2@v1.11.5`
- `github.com/godbus/dbus/v5@v5.2.2`
- `github.com/wailsapp/wails/v3@v3.0.0-beta.24`
- `git.sr.ht/~jackmordaunt/go-toast/v2@v2.0.3`
- `github.com/adrg/xdg@v0.5.3`
- `github.com/mattn/go-colorable@v0.1.14`

实际首先触发的是合并包事实的类型预算：

```text
combined package facts budget exceeded: dimensions=types;
types=71811/50000, symbols=13156/50000, sites=80477/100000
```

这是尝试合并第 8 个包片段时的记录数，不代表 71,811 个互不重复的类型。已发现
218 个包 key/membership；其他包也存在缺依赖导致的 ill-typed 状态。失败后所有
types/symbols/sites 清空，没有发布或复用成功事实缓存。暖运行只复用了 Go 构建缓存。

TS 使用已有 Node v26.13.0 和 TypeScript 5.9.3，默认 30 秒及 512 MiB V8
old-generation 预算不变。两次完整输入均因 worker 内存超限失败：

```text
resource_limit: Worker terminated due to reaching memory limit:
JS heap out of memory
```

两次均为 `complete=false`，事实为空，`cache.hit=false`，没有成功缓存。
原始输出只有父进程重建的失败 envelope，没有 `createProgram`、diagnostics
或导出的阶段边界记录，因此不能把失败定位为构建 Program。350 roots 的独立探针
记录了 Program 和 diagnostics 返回，也不能补足完整 1,459 roots 的阶段证据。
第二次是重复降级，不是暖缓存验收。原生站点数量大于 helper 10 万站点预算，但
原生记录数不等于 compiler 导出的站点数；不能把未触发的后续预算当作首个失败。

2026-11-11 补做了一次带阶段记录的完整输入诊断：冻结副本的 1,459 roots、
28 个配置/包控制文件及全部 8,680 个文件在运行前后均与原清单一致。基于
`cfa55a4c` helper 的可逆观测版到达 `createProgram.before` 后触发
`ERR_WORKER_OUT_OF_MEMORY`，没有记录到 `createProgram.after`、diagnostics 或编码入口。
这仅把本次失败定位到 `ts.createProgram` 未返回的区间，不能反推此前两次失败的阶段。
512 MiB old-generation、28 秒计算及 30 秒 Job 上限不变；单次 Job 耗时 3.616 秒，
峰值 commit 为 695,382,016 字节，采样进程树 RSS 为 716,886,016 字节，最终活动进程为 0。
因此仅优化事实编码或分帧传输不足以解除当前 Program 构建容量障碍。

该次诊断没有完成事实导出。观测版 helper 与绝对 root 都会影响上下文身份，不能
替代生产版本的等价验收；实时 Magpie 原目录另有 110 个 roots 相对旧清单发生变化，
当前源码需要重新建立原生、Go 和 TS 的共同对照基线。

## 当前 TS 上下文校验

生产 helper 现在导出默认配置候选的存在性观测，native 在类型投影前校验格式并
重新检查，保留快照在 rebind 时也走同一校验。旧 TS 快照缺少观测时拒绝接受。
对象数组改用线性迭代，避免 200,000 个候选的平方级扫描。

native 另校验各项目已报告依赖的规范路径及 SHA-256，并对共享路径去重；
相同路径的冲突摘要直接拒绝。配置、外部声明和 package metadata 的内容、
类型或 canonical 目标改变时，parse 和 rebind 均拒绝快照。manifest 源码和
去重后的依赖、正向 readable 观测共用 256 MiB 读取预算。各项目还必须导出
规范化原语观测：存在性、文件/目录类型、canonical/realpath、失败读取、
环境变量及目录成员。配置 include 和 compiler host 共享目录原语，glob
继续使用 TypeScript 自身的 matchFiles。native 在 parse/rebind 时复查；
不可读取的路径、断开的符号链接及目录迭代错误直接拒绝，不当作缺失。
依赖记录、解析观测及目录原始条目各有累计 200,000 上限。目录成员按集合
比较，不依赖 JS UTF-16 排序与 native UTF-8 排序相同。

临时 manifest 和输出改放平台临时目录，清理后再 rebind TS 事实。若用户
把 TEMP 指到项目内，或更广 include 仍观察到临时目录，清理使证据变化时
明确降级。helper 可选缓存写入避开已观察目录树及其别名，发布后复查输入；
此保守规则也可能跳过树内已有子目录的安全写入，树外缓存仍可真实命中。

上下文 gate 的 runner-v3 中 facts、runner、projection、pipeline 共 60 项通过，
1 项因 Windows 文件符号链接权限跳过；目录 junction 重定向另有真实整合。
当时 UBSan facts 为 37 项通过、1 项同类跳过。后续类型顺序修复已经改变
C 实现和测试，当前回归结果见下一节。JS v2 整套自测通过，输入摘要前后稳定。
完整 runner 绑定 465 个直接 C 输入和链接对象；这些不是完整传递依赖或
工具链封存。首次 v2 原生测试的 6 项失败为测试 helper 的 Windows 窄字符
argv 损坏中文临时路径，局部改用宽参数转 UTF-8 后通过，原失败日志保留。

真实 helper 的 6 次旧版/新版集成对照通过。源码保持不变，旧版在 helper
完整返回后、native 接受前同长度修改已存在配置，仍产生 1 条编译器边；
新版对配置及根目录外 `.d.ts` 的同类修改均报告
`TypeScript dependency changed`，撤回全部编译器边并保留 1 条原生调用。
正常及暖缓存运行仍产生 1 条编译器边，变更对照均记录 producer cache hit，
结束后输入恢复原文。此前的晚建配置对照也已验证存在性 gate。

另有 9 次真实 helper/旧新版 native 对照：在 helper 完整返回后、native
接受前，于发现 root 外新增更优先的 api.ts、include 成员 extra.ts，或将
目录 junction 指向内容相同且旧目标仍存在的另一路径。旧版三种变更均接受
并发布 1 条编译器边；新版分别报告 existence/directory/path changed，
撤回全部编译器边，均保留 1 条原生调用及完整计数。新版正常、暖缓存仍发布
1 条边，暖缓存真实 hit；所有输入及别名复位。早期 attempt-02 的 root 内
变更先触发 manifest guard，未被当作本 gate 的旧版反例，原证据保留。

该轮程序 SHA-256 为
`4cb3704bcc1befed1502741189cbf6e1576b642d1188d58625989ffbd3106beb`，
helper 为
`2340329660d3e547e8825a9fd06d0e37113e624699a773d091d0496026044199`。
证据在 `.tmp-compiler-rollout/ts/context-probes/` 的 native-v3、
helper-self-test-evidence-v2 和 attempt-03/real-helper-evidence 文件中。
这些校验复查的是已报告观测，未独立重建编译器完整输入集合；最后复查后
也仍需调用方的 generation 校验。实现及本轮验证未提交，不能替代 TS 整仓
容量、协议、成功缓存/模式一致性及进程树成本验收。

## 当前类型投影顺序修复

修复前 helper 的 3 个小型 Compiler API 对照，没有执行目标代码。
同一 `b.mts` 站点、声明、源码摘要和 dispatch 不变，checker 都返回带 44 个
成员的 Date 且没有诊断。先枚举另一文件的深层声明时，导出 Date 的 44 个
成员全部被省略；只选择 `b.mts`，或将深层声明文件移到其后，则导出全部
44 个成员。仅对 ID 重编号、保留循环与共享关系后的签名图分别为 2 和
147 个节点，后两者图摘要一致。

3 个 worker 均在 512 MiB、28 秒计算和 29 秒父进程期限内退出 0；压缩事实、
全部真实 checker SourceFiles 和输入摘要已封存并复核。这证明首次访问深度
缓存仍影响表示，不能将它解释为 checker 语义差异或整仓容量改善。

独立的单 ID 最小深度补全候选，对每个 checker Type/Signature 只分配一条
记录，更浅需求在原记录中重新展开。它通过上述 Date 的 4 组扩展对照及现有
宿主自测，独立队列 oracle 的 41 个夹具、267 种根顺序逐行比较也通过，
3 个故障注入均被捕获。当前已局部迁入工作区 helper 1.0.1，schema 1、
20,000 条组合类型/签名和全部预算不变；cutoff 在 memo 前，实际展开检查
deadline，仅新 identity 消耗条目预算，更浅展开会清除旧 fields_omitted。
原生精确版本检查及共享测试夹具同步为 1.0.1，旧版本事实拒绝接受。

当前 helper 的真实 Date 顺序回归先在旧实现失败，新实现的完整自测通过；
独立 oracle 再次直接抽取生产编码器，41 个夹具、267 种需求顺序及 3 个
故障注入均通过。契约限定为固定 checker 图和编码需求集合，不保证改变
Program root-file 顺序后语义仍相同。独立真实反例显示合并接口重载会随
文件顺序选择不同返回类型；computed-symbol 显示名中的进程全局 ID 也
不能作为身份。测试保留声明位置、循环、共享及有序边，仅规范化这些显示名。

原生投影同时迁入 exact-context memo：根结果独立保留，无截断结果记录
固有高度；依赖深度或祖先的结果以完整 active mask、frame IDs 和 depth
作键。活动递归先于缓存检查，已返回类型树不再被后续缓存替换改写。状态、
见证及 pointer/slice/map/channel/tuple 构造器共用原 64 MiB 投影预算，
失败锁存后不继续分配，深度仍为 64。

3 个公共 parse/API 回归分别覆盖匿名循环祖先、raw-ID 重排的 64 层截断及
20 层共享 DAG；最后一组同时走 Go snapshot 与 package-fragment 入口。
冻结旧生产 C 的 UBSan 对照 3 项全部失败，新生产整套 facts 为 40 项通过、
1 项 Windows 文件符号链接权限跳过。严格 C11 语法检查和局部冻结投影块
核对也通过。生产 C SHA 为
`5f263f0e1854bf1d7213ff5c12d7f283e166c1f99647b950d167fdb2f252f06a`，
helper SHA 为
`70ddcc616f986345906090491156ad9f69deb8aa38437d80bcf3e0bf71c8f95d`。
证据在 `.tmp-compiler-rollout/ts/type-view-integration/`。这是当前生产路径的
语义回归，不是删减上下文、TS 整仓容量或新传输协议的验收；本批未提交。

当前 native v4 的 runner、projection、pipeline 另有 23 项集成检查通过，
退出 0。stderr 的 762,820 字节是保留的 pipeline 日志，严重错误文本检查
无匹配；不能把它写成空日志。这轮是普通 `-g -O1` 构建，UBSan facts 的
40 项通过、1 项权限跳过单独报告。v4 二进制 SHA-256 为
`59c27174ca07f8737f4b3ea7f1807c3d0548e6b39cd114a5cd1290fa8b981bd1`。

真实 helper 1.0.1 与 native v4 的 5 次整合运行均通过。normal/warm 各保留
1 条编译器边，warm 在 producer 和 native 两侧均是真实缓存命中。helper
输出后晚建配置候选、改变目录成员及重定向 junction 的 3 次运行分别报告
existence/directory/path changed，全部撤回编译器边并保留 1 条原生 CALLS。
Date 的 117 条可达类型/签名记录及 44 个字段穿过真实传输与解析路径，
normal/warm 原始记录相同；输入与链接目标均已恢复。

该夹具还明确暴露已有库存边界：helper 有 3 个 call/new 站点，native 仅记录
`getTime` 的 153–170 及 `Target` 的 263–272 两个字节 span。
`new Date()` 的 120–130 只在 helper 中出现。因此 native 的完整计数标志
不能证明所有 helper 调用都进入原生库存。首次脚本误把库存断言为 3 而失败，
原始日志保留；最终检查精确核对两个 native span，并保留 constructor 缺口。
完整证据在 `.tmp-compiler-rollout/ts/type-view-real/`，不计为 Magpie 整仓验收。

该候选的独立 350-root 容量 gate 仍在 20,000 条类型记录处拒绝，返回空事实；
worker 退出 0，但 gate 根进程退出 1，没有超时。Windows Job 耗时 8.177 秒，
峰值 commit 647,639,040 字节，采样 RSS 峰值 671,387,648 字节，结束时活动
进程为 0。固定快照 8,680 文件、143,926,547 字节前后摘要相同。此结果表明
消除按深度复制仍不足以通过容量 gate；没有重跑失败的 1,459-root full，
也没有提高预算或将 350 roots 当作完整验收。

另排除了在 `findSourceFileWorker` 完成本文件依赖处理后清空 statements
的库存候选。15 个 SourceFiles 的顺序、NodeNext 模式、包 redirect、三斜线、
ambient 和 JSX/helpers 观测对齐，但 JS 的语法诊断 8010 消失。独立 20 个
函数各含 2,000 条声明的夹具中，nested dynamic import 的 parent 链仍保留
2,001 条 body statements；两次 GC 后保留堆为 37.077 / 37.111 MiB，未下降。
小型库存对照及原始日志在 `.tmp-compiler-rollout/ts/program-inventory/`。
未调用 checker 或重跑整仓；此证据只排除该具体清空实现。

## 运行时宽度对照与实际诊断

本轮新增官方 Node v22.23.4 win-x86/win-x64 的同版本对照，两个独立 exe
均按官方 `SHASUMS256.txt` 核对。不安装、不替换默认运行时；TypeScript 5.9.3
及生产 helper 不改，所有观测插入均可逆恢复为上述 helper SHA。`CBM_NODE_COMMAND`
已有运行时选择入口，但此实验尚未验收生产运行时切换。

先用原 350-root 候选作内存对照；它不是全量输入或已认证的分析分片。
两个架构加载的 407 个文件及顺序、1,000,708 个 AST nodes 完全一致，
诊断均为零；随后都在同一 20,000 条类型预算处拒绝，事实为空。

| 同版本运行时 | Program 返回时 heapUsed 字节 | Job 峰值 commit 字节 |
| --- | ---: | ---: |
| Node v22.23.4 x64，350 roots | 225,930,352 | 547,868,672 |
| Node v22.23.4 ia32，350 roots | 128,212,308 | 364,707,840 |

这次实测的内存差异支持仅做一次 ia32 完整输入探针，未重跑未改变的 x64
完整失败路径。完整 1,459 roots 全部出现在实际加载清单中，Program 返回
1,517 个 SourceFiles、3,125,266 个 AST nodes，heapUsed 为 343,099,460 字节。
随后 `getPreEmitDiagnostics` 返回项目错误，未进入编码，所有事实数组仍为空。
Job wall 7.517 秒、全树 CPU 10.250 秒、峰值 commit 576,188,416 字节、
采样 RSS 594,395,136 字节，worker 退出 0，gate 退出 1。

为定位新阻塞，另一次只补取 helper 原有诊断的受监督运行得到 17 条 Error：
`2304` 为 5 条、`2307` 为 7 条、`2339` 为 5 条，全部来自
`internal/agent/pi_extension.ts` 和
`internal/plugin/testdata/pi/extensions/fakepi.ts`。
内容包括缺少 `__MAGPIE__`、`URL`、`queueMicrotask`、`structuredClone`，
缺少 `node:*` 与 `@earendil-works/*` 声明，以及 `images`、`usage`、
`errorMessage`、`env` 属性错误。未修改目标源码、补宽松声明或跳过诊断。
该次 Job wall 7.686 秒，峰值 commit 588,857,344 字节；同样拒绝全部事实。

已读源码还表明，`__MAGPIE__` 是 Go 嵌入 TS 模板后以真实配置 JSON 替换的
运行时参数，并非已经找到的 TypeScript 声明。fixture 的 `package.json` 仅有
模块类型和扩展入口，没有 dependencies、devDependencies 或 types。
`body.images`、`out.usage`、`out.errorMessage` 的部分错误直接来自本地对象
推断，不能承诺补齐外部依赖就会全部消除。当前没有确认 collector 漏读了可直接
采用的真实配置或声明；Pi 安装链、loader 和全部祖先配置尚未穷尽核对，不作
“整个 snapshot 没有配置”的结论。目标源文件及生成流程均未执行或改写。

四次运行前后均逐项复核固定快照 8,680 文件、143,926,547 字节，以及全部
1,459 roots 的原始清单摘要。所有 Job 无超时、活动进程归零。512 MiB 仅指
worker 的 V8 old-generation 设置；28 秒计算、29 秒 parent 期限不变，
不能将这些结果称为全进程内存不超过 512 MiB。Job 测量包含后代进程，
并未设置同值的 Job 内存上限；采样工作集也不是 commit。

证据位于 `.tmp-compiler-rollout/ts/runtime-width/`。准备清单封存了 helper、
编译器、runtime、manifest 与可逆观测版，但未在执行前封存测量脚本；第四次
直接调用的 Job 参数保留在会话工具记录，未单独落盘 launcher。独立审计
明确保留这些证据绑定限制，未为此重复运行。此结果只证明该运行时能返回
完整 Program 并按真实诊断拒绝，不证明完整 checker 查询、导出、架构间事实
等价、缓存、依赖重算、串并行或协议验收通过。

## 已排除的 parent 初始化候选

在独立副本中仅将 `createCompilerHost` 的 `setParentNodes` 从 true 改成
TypeScript 默认的 false，再加入可逆的逐文件标量观测。候选完整宿主自测通过；
生产 helper 未采用该改动。完整 1,459 roots 仍使用原来的单一 inferred Program、
512 MiB old-generation、28 秒计算及 30 秒 Job 上限，运行依然 OOM。

OOM 前已返回 1,298 次 `getSourceFile`，含 1,297 个清单 roots 和 1 个实际加载
的 JSON 依赖，累计 2,781,955 个 AST 节点、17,819,315 个源码字符，无重复解析
路径。最后一条完成记录的 heap used 为 530,305,432 字节。随后第 1,299 次调用
未返回，`createProgram`、diagnostics 和编码均未完成。这不证明该活动文件是
内存根因，也不是完整 Program 的内存下界。

Worker 和 Job 均以 1 退出，Job 耗时 3.689 秒、峰值 commit 692,830,208 字节、
采样进程树 RSS 713,854,976 字节，最终活动进程为 0。固定副本全部 8,680 文件、
143,926,547 字节及 10 个准备输入前后一致。仅推迟 parent 初始化不足以解决
容量障碍；不能将此候选、子集或流式编码单独称为整仓增强通过。

## Node 布局候选与新闭包观察

独立候选按 SyntaxKind 使用不同 Node 构造器，保留原 10 个 own 字段、
顺序、描述符及 prototype，parent 仍为 true。三个最大文件的 parser 比较、
clone/factory 检查、宿主自测和小型事实/诊断比较通过。单次 parser 样本的
驻留 heap 减少 4,606,408 字节，约 6.58%；不能外推完整 checker 的收益。
候选还有外置 hook 未纳入 helper/cache 身份、恢复 getter 后 factory 仍缓存
新构造器两个接入缺口，生产没有采用。

保持全部 1,459 roots、单 Program 和原预算的一次完整运行仍 OOM。返回了
1,378 roots 加 1 个 JSON、2,950,899 nodes；81 roots 尚未返回。
`createProgram` 未返回，diagnostics 和编码没有进入；待返回文件不构成根因证明。
Worker/Job 均退出 1，无 timeout，活动进程为 0；Job 耗时 4.746 秒，
峰值 commit 746,905,600 字节，采样进程树 RSS 750,223,360 字节。
37 条原始绑定及固定源码清单经独立审计匹配，不能把局部比较算作整仓通过。

另一私有 sparse 候选把五族 allocator 的原子默认值移到各 SyntaxKind 原型，
保留 pos/end/kind own 字段，并在 TypeScript 两处 clone 入口恢复默认 own 字段。
不补偿时，clone 会复制 source 的 ID、parent 和 modifier cache，ID 冲突会进入
checker 缓存。候选仅在隔离进程内 `_compile` 修改后的编译器，不改安装文件；
原编译器、实际内存补丁和 loader 摘要均绑定，实验禁用缓存。

补偿后，10 组 clone 和 TS/JS/TSX 三组 parser 对照通过；完整小夹具的 16 个
sites、1,834 个 types、18 个 symbols 及 TS2322 诊断与 stock 一致，只归一化
已重新计算的四项身份字段。三个最大源码的有效字段指纹相同，单次保留 heap
从 69,999,904 降至 64,531,864 字节，减少 5,468,040 字节，约 7.81%。
这不证明公开 AST 的反射兼容；loader 的进程内 Map 复用也没有再次检查文件摘要。

完整 1,459 roots、同 Program 和原 512 MiB / 28 秒计算 / 29 秒父进程 /
30 秒 Job 的一次测试仍在 Program 返回前 OOM。已返回 1,399 roots 和 1 个
JSON，累计 2,984,736 nodes、18,941,237 chars；60 roots 尚未返回，
diagnostics 和编码均未进入。Job 耗时 5.038 秒、峰值 commit 667,615,232
字节、采样进程树 RSS 684,429,312 字节，退出 1、无 timeout、活动进程为 0。
20 项准备输入、6 项原始产物及 8,680 个源码文件经独立复核匹配。
候选没有采用；停止将构造器或默认字段微调作为已解决容量问题的路径。

此前重新运行的完整 standalone parse/bind/resolver catalog 没有创建
Program/checker：扫描 1,459 roots 和 58 个依赖候选，共 1,517 files、
3,063,564 nodes、257,642 calls。37 roots 含 JS global augmentation。
Job 耗时 7.016 秒、峰值 commit 396,804,096 字节、退出 0；
1,531 个读入哈希、148 个不存在配置探测和源码清单稳定。
这些结果没有证明真实 Program 成员、装载顺序或语义非干扰。

补充写入扫描覆盖 for-in/of、递归解构、默认值、rest 和解构 require，
9 个不同目标的自检通过。全量观察到 2 个直接 imported writers，没有新增
直接写入目标；间接别名、computed/escaped effects 和 checker unalias
仍未证明，零新增不表示没有副作用。复用原 planner 产生 1,102 个结构候选，
签发的非干扰证书为 0；6,694 个未解析 resolution 涉及 33 个 specifier，
另有 2 个动态源和 37 个 global effect 源。候选结果只记录结构和拒绝原因，
没有授权拆 Program，也不能让当前单 Program 释放其持有的 AST。

## schema 1 进程树成本

Windows Job 在根进程 suspended 时接管，再 resume；CPU、进程数和峰值提交内存
涵盖已经退出的子进程。等待 ActiveProcesses 归零后记录结果，超时会终止整个 Job。
工作集每 20 ms 请求采样，可能漏掉短峰，且共享页可能重复计算。
采样器和 PowerShell Add-Type 的开销在测量之外。

| 直接运行 | Wall 秒 | 全树 CPU 秒 | Job 峰值提交字节 | 采样工作集峰值字节 |
| --- | ---: | ---: | ---: | ---: |
| Go cold | 26.728 | 145.188 | 2,986,098,688 | 1,611,071,488 |
| Go build-cache warm | 8.030 | 12.859 | 1,233,264,640 | 1,191,485,440 |
| Go 精确诊断 warm | 8.199 | 11.313 | 1,213,476,864 | 1,166,049,280 |
| TS cold | 3.113 | 7.391 | 658,804,736 | 641,990,656 |
| TS repeat | 2.668 | 6.297 | 652,877,824 | 640,495,616 |
| 原 Magpie 原生 seq | 132.622 | 168.469 | 1,826,603,008 | 1,345,789,952 |
| 副本原生 seq | 157.323 | 182.219 | 1,835,794,432 | 1,356,808,192 |
| 副本原生 warm NOOP | 6.034 | 2.016 | 65,011,712 | 48,279,552 |
| 副本 Go-only par | 109.072 | 337.875 | 3,352,182,784 | 2,418,184,192 |
| 副本 TS-only par | 82.990 | 212.750 | 1,761,058,816 | 1,542,094,848 |
| 副本 combined seq | 255.701 | 394.906 | 3,130,146,816 | 2,347,151,360 |
| 副本 combined par | 113.919 | 239.094 | 2,101,456,896 | 1,948,647,424 |
| 副本 combined spill | 90.586 | 189.844 | 1,437,134,848 | 1,316,114,432 |
| 副本缺 Node par | 71.643 | 185.109 | 1,755,492,352 | 1,548,709,888 |
| 副本缺 Go 和 Node par | 68.034 | 164.422 | 1,788,063,744 | 1,564,745,728 |
| 副本 combined 同 DB repeat | 141.542 | 270.156 | 2,073,518,080 | 1,928,527,872 |

这些是同机存在其他验证负载时的单次观察，不是隔离 benchmark 或跨平台性能预算。
集成运行也逐步复用了 Go 构建缓存，不能从这些 seq/par/spill 数据推算受控加速比。
所有以上根进程正常退出、无 host timeout，所有子进程已退出。Go cold 的 Job 共计
771 个进程，不能只用 helper 的工作集表示这次增强成本。
combined 同 DB repeat 实际记录 `incremental.force_full`，原因是
`typescript_compiler_context_changed`；两个 helper 仍降级。这验证了失败上下文没有
复用为成功缓存，不替代成功事实的 warm 或依赖重算验收。

## schema 1 降级验收

每次都使用副本的全部发现文件和完整语言 manifest。Go-only、TS-only 和 combined
均记录具体失败原因，全部 compiler-static 边、compiler-external 站点及 helper
事实站点为零。缺 Node 运行记录 `helper_spawn_failed`；没有把启动失败当作禁用。

原生与 Go-only、TS-only、combined seq，以及 combined seq/par 的完整对照已通过。
比较覆盖原始 manifest、节点身份、按端点和类型分组的全部边、完整站点语义行及
逐文件 call_summary，五组双向差均为零。718,341 个站点的分类、内部目标和引用
不变；没有新目标可抽查，也没有目标丢失或改变候选。combined par/spill 对照也已
通过，构成原生到 combined seq、par、spill 的严格等价链。原生与缺 Node、缺
Go 和 Node，以及 combined par 与同 DB repeat 的完整对照均已通过。双工具缺失
时，Go 明确报告 Go 可执行文件不存在，TS 报告 `helper_spawn_failed`；两者均为
degraded，未发布事实，也未改变任何站点。

## 已交付的降级诊断

原生导入层此前把 helper 的资源错误和预算错误统一成“不完整快照”，无法判断
整仓失败原因。本轮仅保留有效协议头后的有界 status 和首条错误/说明，清洗控制
字符并按 UTF-8 边界截断；无效 schema/version/language 仍使用通用拒绝原因。
不完整事实继续全部拒绝。Go 的合并预算错误另外报告触发维度及尝试计数/上限。
保留的是 Go 首条错误和 TS 顶层说明，不是完整诊断数组；部分 TS 类型错误仍会
概括为 `Project has TypeScript errors`。

此修复不改变预算、编译器上下文、目标匹配、成功缓存或 partial 接受策略。
完整 rollout 仍需要扩大处理能力，不能把这个诊断交付称为整仓增强通过。

诊断及调用链已独立静态审计，未发现阻塞缺陷。UBSan runner 覆盖四个 compiler
suite 的全部 40 个 case：第一批 39 个通过，最后一个在 host 的 300 秒总时限被
终止；该 case 单独重跑 54.929 秒通过。没有把首次批次写成正常结束；所有 Job
子进程均已退出。Go helper 测试 12 个通过，1 个因 Windows symlink 权限跳过。

实际验收 runner 与 Go helper 的 SHA-256 分别为：

```text
runner: fc6c6f0dfa72dcbc3b8baf0a86fdf76b4cf4226acc442a3d8633a8dd07848ae5
Go:     3b4f9c04ce77dbc92f9484c70f3b0257fa0e3967b792950d253a276ecd941f72
```

## 下一步

### 第四阶段平台验收更新（2026-11-21）

- `b027e087f` 完成 Linux cgo 平台路径。GTK3 通过 4 个同包头文件目标、
  10 个 cgo preamble 目标和 5 个 SDK 外部目标。GTK4 通过 9 个 preamble
  目标和 3 个 SDK 外部目标。每条调用、声明 SHA、名称 span 和 `CALLS`
  策略均逐条复核，未保留 `.tmp-rebase-*` 目标。cgo 开关、NOOP、声明移动、
  关闭 cgo 和同名 Go 函数生命周期均通过。
- SQLite 已覆盖无类型普通列和生成列、无类型 `ADD COLUMN`、列级与表级键的
  排序规则、命名 `UNIQUE`、同列多个外键，以及同文件单列和复合隐式主键绑定。
  `335f924db` 保留同一列对的全部引用位置，验证了串并行输出、增量编辑和删除。
- 浏览器 108 个固定站点中 52 个有精确目标。`089dd3c70`、`85266dd1a` 和
  `cfe0c566e` 分别验证闭合路由、只读 Locator 等待及插件路由分支。JavaScript
  立即调用箭头函数内新增 8 个局部调用目标，形成 2 条 `CALLS`。
- 显式配置 DOM 的稀疏项目可对 `fetch` 返回值及其直接 `Promise.then` 回调内的
  `Body.json` 生成外部依赖诊断。Magpie 隔离配置的整仓对照验证 12 处。默认
  Windows 图谱沿用原推断配置。
- Windows 整仓对照有 769,892 个调用、102,141 个节点和 567,452 条边。版本 100
  验收耗时 113.31 秒，Go 阶段 18.92 秒，6 GiB Job 峰值 2.65 GiB。Windows、
  GTK3 和 GTK4 分别对照各自构建输入，选中的 Go 文件剩余 0 个未解析调用。
  Linux 两个构建各核对 502,338 条 Go 调用记录。
- macOS 仍需要原生 runner。现有 60 个 Darwin Wails 站点已按源码 SHA 和 span
  复核，平台 gate 与 ARM64 helper 已准备。
- `6fbcfd156` 验证 Gateway 跨 CommonJS 路由工厂的第一处调用。
  `renderGatewayView()` 接到页面脚本中已校验源码 SHA 和声明范围的目标。
  `90722c336` 验证 `Locator.nth().waitFor()` 以及后置路由的范围，
  绑定同文件内的第二处 `loadGatewayKeys()`。两次整仓对照各改变一处
  调用记录，固定样本变为 54 个精确目标和 54 个动态调用。
- `9807183a9` 将 SQLite 同文件绑定扩展到带引号的表名、列名和完整
  `COMMIT` 事务。发现 AST 错误及 `SAVEPOINT` 或 `ROLLBACK TO` 时，
  跳过依赖事务状态的绑定。76 项 C 回归覆盖串行、并行、回滚和
  100→101 重建后的 NOOP。Magpie 的 `opencode.sql` 新增一条表边和一条
  列边，769,892 条调用记录在 SQLite 对照中逐项一致。合并候选的 Windows
  整仓用时 115.46 秒和 2.61 GiB，Go 阶段用时 18.87 秒。
  GTK3、GTK4 的 v101 对照也各得到两条外键边，保留全部 769,892 条调用，
  两套清单选中的 Go 文件均为 0 个未解析调用。
- `88eeee158` 在每文件调用摘要中公开 Go 构建选择证据。仅当清单完整、
  `go list` 未报告该目录错误且源文件 SHA 一致时，才记录
  `not_selected_by_go_list`。证据改变会使 NOOP 失效。三套验收分别标记
  Windows 的 684 条、GTK3 的 1,050 条和 GTK4 的 1,060 条未解析调用，
  对应 92、141、142 个文件。各套 769,892 条调用记录及图谱边逐行一致。
  Windows Go 阶段为 19.12 秒，Job 峰值为 2.66 GiB。
- `1c39efa33` 让 SQL 词法识别标识符里的双写双引号和反引号，保留
  显式及隐式外键的原始字节范围。SQLite 执行对照、78 项 C 回归、
  20 项语法用例、102→103 重建和随后 NOOP 均通过。版本 103 在 Windows、
  GTK3、GTK4 分别与版本 102 整仓对照，调用、节点及边逐条一致。
- `7d12a8a36` 将两处 Sessions 测试中的 `show("sessions")` 绑定到
  `app.js`，基于 Node 测试回调及 teardown 的证据验证执行顺序。
  固定样本为 56 个精确目标和 52 个动态调用。
- `fc9bbb9bd` 支持至少一端显式使用 `TRANSACTION` 的 SQLite
  `BEGIN` / `END`，包括文件末尾省略分号。79 项 C 回归、21 项语法
  用例及 103→104 重建与 NOOP 均通过。Windows、GTK3、GTK4 各自保留
  769,892 条调用，以及各自的节点和边。Windows Go 阶段用时 21.29 秒，
  Job 峰值 2.61 GiB。
- `f44cd9cdf` 解析插件测试的 `show("providers")`，固定样本达到 57 个精确
  目标和 51 个动态调用。整仓对照只改变该调用的位置记录。
- `f10180ddf` 支持 SQLite 建表、改表和外键中的方括号名称。81 项 C 回归、
  22 项语法用例以及 104→105 重建和 NOOP 通过。三套平台各自保留
  769,892 条调用记录和 7,420 份文件调用摘要。整仓对照的 6 条移除边均来自
  以前被计作引用的 `CREATE TABLE` 声明。索引和插入语句的原始引用位置保留。
- `70742132d` 支持 SQLite 的 `CREATE INDEX … ON` 与 `INSERT INTO`
  绑定同文件已声明的表，并记录原始字节范围。Windows、GTK3、GTK4
  分别新增两条 `USAGE` 边，覆盖 28 处引用，另有四条已有边补齐
  31 处位置。三套图谱分别保留 769,892 条调用记录和 7,420 份摘要。
  85 项 C 检查通过，覆盖混合拼写、跨文件回退、串行和并行索引，以及
  105→106 重建与 NOOP。
- `d10b7e080` 解析 Magpie 的 `provider-detect-draft.test.cjs` 中经
  `serve` 和 `answer` 转发的四处 `json()`。Windows 整仓新增一条
  `CALLS` 边，另外 769,888 条调用记录和 25,458 份既有 TypeScript
  证据逐项一致。目标节点的 importance 随入边变化。语义相似边发生重排。
  169 项生产端检查及 58 项原生 C 检查通过，另有 1 项 C 跳过。
  Go 保留 487,078 份事实，用时 19.15 秒，整仓 Job 峰值 2.65 GiB。
- `1efc6eef3` 支持 SQLite 建表和外键中的单引号表名。116 项 C 检查、
  23 项语法用例及 106→107 重建和 NOOP 通过。Windows、GTK3、GTK4
  的整仓节点、边、调用记录和文件调用摘要在各自平台内逐项一致。
- `2aac82692` 解析 `setTimeout` 和本地 `new Promise(…).then` 中的两处
  `json()`。Windows 整仓保留 25,462 份既有 TypeScript 证据，调用记录
  只改变这两处。Go 阶段用时 18.46 秒，整仓 Job 峰值 2.73 GiB。
  原生测试复验 Node 和 Promise 声明的字节哈希。
- `882a88ab8` 将全量 TypeScript 证明中已检测到写入的外部目标保留为动态。
  Node 的原生图谱保留正常的 `Response.json()` 外部声明，并将可见的原型
  替换标为动态调用。Magpie 的 769,892 条调用、节点、边和 TypeScript
  证明逐项一致。
- `b8b0f6d4d` 将标准 `Object.defineProperty` 和 `Reflect.defineProperty`
  对可解析属性的写入纳入证明，两条入口均有正反例。Node 原生对照确认
  `Response.prototype` 上的反射写入将对应调用归为动态，Magpie 整仓证据逐项一致。
- `9948e401d` 核验 `group-morph.test.cjs` 中工厂的两个实参来源，解析
  第 39 行 `saved.then` 内的 `json()`。Windows 整仓只改变该调用记录，
  25,464 份既有 TypeScript 证据逐项一致。Go 阶段 17.90 秒，Job 峰值
  2.66 GiB。177 项 TypeScript 检查和 74 项 C 检查通过，1 项 C 跳过。
- `5192689e6` 修正 TypeScript 数组与元组证明的字段约束。独立 Node 类型配置
  下，原生索引接受 `publish.mjs:36`、`record.mjs:116` 和 renewrace 插件
  的 `index.js:20`，三处均归为外部依赖。Windows 默认整仓的 769,892 条
  调用及 TypeScript 证明逐项一致。
- `4d40261a1` 识别通过标准 `getPrototypeOf` 获取实例原型后的属性写入。
  使用显式 Cloudflare 类型时，`site/worker.js` 的五处 `Response.json()`
  在原生图谱归为外部依赖。替换原型方法的反例让五处归为动态。Windows
  默认整仓的 769,892 条调用、节点、边和 TypeScript 证明逐项一致。
- `d35048647` 恢复 Claude 用量测试第 176 行的 `loadQuotas()`。
  固定样本保留 57 份已有证明并新增这一处，余 50 个动态调用。
  Edge 夹具核对了启动脚本字节与目标函数，14 个拒绝用例及原生消费测试通过。
  Windows 整仓新增一条 `CALLS` 边，其他 769,891 条调用记录逐项一致。
- 最新 v107 对照中，Windows、GTK3、GTK4 分别有 684、1,050、1,060 个
  Go 未解析调用，均位于本次构建未选中的文件。Windows Go 阶段用时
  20.82 秒，Job 峰值 2.65 GiB。macOS 的 60 处 Wails 调用仍等待原生 SDK 验收。
- `d239fe9fc` 将可注入或已改写的异步返回值所产生的外部目标保留为动态。
  Node 配置下，真实 `credits-cli.mjs:83` 与全局 fetch 改写均归为动态。
  默认 Windows 整仓的调用、节点、边和 TypeScript 证明逐项一致。
- `d081d9494` 支持 SQLite 的 `t.[x]`、`NEW.[x]` 和 `OLD.[x]`。
  117 项 C 测试、23 项语法回归、107→108 重建和 NOOP 通过。
  Windows、GTK3、GTK4 各自的 769,892 条调用、节点、边和摘要逐项一致。
  Windows 串行复验 Go 阶段 33.09 秒，Job 峰值 2.67 GiB。

第三阶段的有界部分增强见本文开头；完整类型覆盖仍需处理以下真实容量和环境问题：

- Go 已在原预算下完成全部 218 个变体的 compact v2 生产、原生消费及
  四模式一致性验收，保留完整清单、局部身份和生命周期。继续维持默认 schema 2
  及显式 profile 边界；该结果不扩大为任意项目完整覆盖或独立逐站点语义证明。
- TS 优先保留同一个完整 Program，只划分输出 scope；这不要求先证明
  Program 可以独立分区。只有拆 Program、删上下文或释放 AST 时，才必须
  证明 module/script/augmentation 及反向 writer 闭包的语义非干扰。
  按目录或 package.json 任意切分 inferred Program 会改变共享全局语义。
  输出分片需完整 owner index、明确 scope 局部 ID 和 native 顺序消费；全部
  index、片段、实际身份及投影仍累计计费，不能逐片重置原全局额度。
  单做输出流式化或项目缓存，也不能证明完整 Program/checker 的内存峰值已降低。
  新 ia32 运行时及 lexical partial 已接受窄范围局部直接目标；完整类型导出仍须
  建立真实宿主配置与可达声明环境，17 条诊断的逐项审计已完成，尚未修复。
  改变环境须重新封存上下文，不能用
  类型桩换取通过；跨模块、函数值与回调目标不由 lexical 证明扩大准入。
- 新 catalog 与 effects 的候选布局已完成，但没有获得非干扰证书。当前 helper
  已修复首次访问深度污染，原生深度/活动路径缓存也已接入并通过真实解析
  回归；固定 checker 图的独立审计通过，但 350-root 容量仍失败。下一步
  需要保持完整上下文和诊断的有界表示。旧 `(type, depth)` DAG 和单 ID
  补全均不能作为已通过的容量方案重复；parent 初始化、保形 Node 构造器
  和补偿 clone 的 sparse 默认字段均未通过完整 Program 容量门。
  追加 revision、磁盘 latest-revision 消费者及生成端完成行逐出已通过两 roots
  契约；完整 roots 的生产额度曾在 20,001 个身份处拒绝，本轮私有 census 又在
  250,001 个身份处拒绝。后续明确完整 manifest 下的有界处理单位、预算策略及
  生产接入，再验收实际容量。
- partial 错误项目现已通过显式 lexical 快照复用，健康项目在混合批次仍重建。
  本轮已接受完整 generation 和事实复验后的 live NOOP；源码或上下文变化时，
  partial 仍强制 full，不允许包闭包修复。helper 的 partial 缓存命中自身
  不能替代 native 门和数据库不变证据。

Go 分片方案的最小契约是完整 coverage index 加独立包片段，保留局部 ID；文件的
所有实际 package/test variant 均成功且站点证据一致时才具有权威性。不完整成员
保留原生解析，完整成员间冲突则明确 unknown。片段校验、总内存/字节预算和 arena
生命周期必须同时落实；初版 partial 强制 full planning，不复用旧 NOOP/closure。
早期决策原型通过 22 项检查；当前生产实现和整仓部分覆盖的验证见本文开头。
早期检查不代表整仓成功；全部 218 个变体的后续验收见开头 compact v2，
TS 容量仍未通过。

TS 使用当前 helper 选项做逐文件 AST/binder 初筛，1,459 个文件均为 external
module，仍有 37 个文件贡献 `jsGlobalAugmentations`。这没有建立完整 Program，
不能证明项目隔离。更小的反例已通过真实 helper：`target.mjs` 内声明 `Target`
并直接调用，另一个反向导入者写 `api.Target = ...`；完整输入将该调用判为
`function_value`，只取 target 正向闭包却判为 `static`，源码 SHA 和 span 相同。
因此只补共享 global/ambient 文件仍不够；分片还须保留 imported binding 的写入
摘要及其反向影响，并用完整 Program 对照证明 dispatch 和类型视图不变。

完整 AST 初筛还计得 257,642 个 CallExpression/NewExpression，使用 helper 相同的
导出 predicate，必超单快照 100,000 站点预算。即使所有 offset 降为 0/1，仅保留
path/hash 和必要 span 的 JSON 下界也达 46,266,882 字节，超过 32 MiB 输出限制。
因此完整类型与全站点导出仍须改分片协议；当前只导出已证明的 sparse 局部目标，
不能把部分准入等同全站点覆盖，或以只取少量文件、提高预算代替整仓验收。
weak import-component 加共享 global 源码的候选边界，仍未证明 checker 全等及
资源预算；下一实现需显式区分完整 manifest、context-only 源码和实际输出 scope，
对尚不能证明上下文不变的 module/export/global 目标保留 unknown/function_value。

- 语义索引 v109 修正视图和 `CREATE TABLE AS SELECT` 的表依赖提取。
  同一作用域内且拼写完全相同的 CTE、子查询别名和表值函数别名不再指向同名表。
  SQLite 3.51.3 运行了 7 个对照视图，覆盖嵌套、递归和 schema 限定引用。
  Windows 通过 117 项解析测试和 5 项定向回归，包括 108→109 重建后的 NOOP。
  Windows、GTK3 和 GTK4 各自的 769,892 条调用、节点、边和调用摘要与 v108
  逐项一致。Windows Go 阶段用时 21.95 秒，6 GiB Job 峰值为 2.65 GiB。
- 语义索引 v110 支持 `FROM`、`JOIN` 和 `WITH` 中的方括号名称，包括
  `main.[t]`。常驻 `main` 视图可绑定同文件中唯一可确定的表，重复引用保留每处
  源码跨度。24 项语法测试、117 项解析测试、7 项定向 C 回归和 109→110 重建后的
  NOOP 均通过。原生串行和并行向同一目标发边，11 个不确定绑定的控制用例均无
  错误边。Windows、GTK3 和 GTK4 每套索引保留 769,892 条调用，节点、边和
  调用摘要与各自的 v109 逐项一致。Windows Go 阶段用时 26.86 秒，Job 峰值
  为 2.62 GiB。
- 语义索引 v111 修复 v110 触发器中的同名 CTE 和外部 schema 误边。
  SQLite 执行确认触发器通过 CTE 读取 `u`，图谱现仅保留实际表依赖。
  117 项解析测试和 4 项定向回归通过，覆盖串行、并行及 110→111 重建后的
  NOOP。三套平台的调用、节点、边和摘要与各自的 v110 逐项一致。
- 语义索引 v112 解析显式和隐式方括号关系别名。`[NEW]`、`[OLD]` 遮蔽触发器
  行时保留真实表边，同名实体表不再收到别名声明的边。25 项语法、117 项解析和
  4 项定向回归通过，包含 111→112 重建后的 NOOP。Windows、GTK3、GTK4 各自的
  769,892 条调用和图谱与 v111 逐项一致。Windows 与 Linux 并行运行的一次
  捕获达到 300 秒整仓期限。单独复跑耗时 140.07 秒，Go 阶段 23.25 秒，
  6 GiB Job 峰值为 2.69 GiB。
- 语义索引 v113 支持可验证的裸 `BEGIN … END;` 建表事务外键。限定为有
  SQLite 方言证据、至多 128 张表的 1 MiB 内单个顶层建表块，逐句用 SQLite
  `prepare` 校验并核对重复名称和分隔符。27 个原生对照、117 项解析测试、4 项
  定向回归及 112→113 重建后的 NOOP 全部通过。三套平台各自的 769,892 条调用
  和图谱与 v112 逐项一致。Windows 整仓用时 117.41 秒，Go 阶段 19.76 秒，
  6 GiB Job 峰值为 2.62 GiB。
- 语义索引 v114 支持文件末尾省略分号的裸 `END`，包括末尾的行注释和块注释。
  复用 v113 的事务与建表校验。重复表名、无效后缀与缺少 `END` 的用例均未产生
  外键边。25 项语法测试、75 项 AST 对照、117 项解析测试和 4 项定向回归通过，
  包含 113→114 重建后的 NOOP。Windows、GTK3 和 GTK4 各自的 769,892 条调用
  与图谱和 v113 逐项一致。Windows Go 阶段 35.43 秒，Job 峰值为 2.70 GiB。
- 语义索引 v115 将同一事务中引用已声明表和列的简单 `CREATE INDEX` 纳入验证。
  同名表或索引会使事务绑定失效。SQLite 31 个原生对照、117 项解析测试和 4 项
  定向回归通过。有效事务保留两个索引表名跨度，114→115 重建后 NOOP 通过。
  Windows、GTK3 和 GTK4 各自的 769,892 条调用和图谱与 v114 逐项一致。
  Windows Go 阶段用时 36.30 秒，6 GiB Job 峰值为 2.66 GiB。

第四阶段剩余证据边界

- 默认 Magpie 的 JS `json` 还有 1 个动态和 37 个未解析调用。显式配置 DOM 的
  桌面和网站分别确认 12 个、1 个外部调用，独立 Node 和 Cloudflare 配置
  分别确认 3 个、5 个外部调用。最后一处动态调用经过 `held.push` 和
  `splice` 传递闭包，`node:vm` 间接替换 `splice` 的反例仍能绕过原型检查。
  37 处中有 14 处位于 worker 测试。Node 定向运行确认这 14 处使用原生
  `Response`，显式 Node 和 DOM 配置下的接收类型仍为 `any`。静态候选可沿
  字面量路径定位 `/api/partners` 的返回工厂，分支内的间接原型改写会让同一
  调用执行替换后的方法，因此保留这批诊断。
- Playwright 固定站点还有 50 个动态调用。两处 `balanceError()` 仍需要
  验证点击处理器对页面绑定的影响。
  搜索键测试的三处 `hhmm()`、`intlLang()` 已在 Edge 确认目标。修改宿主端
  `new Function` 的计算内容后，原测试仍通过，两处 `intlLang()` 实际命中替换
  函数，因此仍缺宿主初始化的静态证明。
- SQLite 跨文件和 ALTER 后的外键绑定需要迁移顺序与目标版本。
  冻结 Magpie 的三份 SQL 分别初始化独立数据库。三套图谱各有 31 条同文件
  SQL `USAGE` 边。`projects`、`thread_sections` 和 `project` 的声明均未出现在
  这三份 SQL 中。
  裸方括号表达式存在歧义，SQLite 将 `[x]` 解释为标识符，DuckDB 将同样
  的文本解释为列表。裸 `BEGIN` / `END` 包含数据写入或依赖前置 schema 状态时
  仍需要额外的解析和执行顺序证据。

## 证据保留和清理

2026-11-15 将 attribution attempt-1 的 4 份已结束 SQLite 无损归档，
原件共 4,152,098,816 B，ZIP 471,944,207 B，净减少 3,680,154,609 B
（未扣新增元数据，非物理分配实测）。4 个成员逐流往返核验长度及 SHA，
删除后另行重新打开 ZIP 独立复核全部成员、归档摘要和原件不存在。
86 份当前元数据中的 4,999 个绝对路径无候选命中，包含 v6、Program v2/v3
及 Go modfile-2 的完整生命周期记录。规范路径、祖先重解析点、SQLite
sidecar、读写锁及两次 CIM 空闲检查通过；当前仍引用的 `evidence.py`、
`compare-attribution.py` 与所有脚本、报告留在原处。
归档 SHA-256 为
`1fdfd895dd8d4fdc6c6fe3407fd551240d1f4a5c29efb86890c4cd9f9dccca99`，
`stage3-cleanup-20261115-v1/execution.result.json` 的 SHA-256 为
`450acec32cfc9cc7a7c54e830f3d679e994ab60bca267c37ed6e99c862587074`。
控制台对 ordered dictionary 的 Select-Object 投影显示 null；落盘报告
complete=true，4 个原件均不存在，没有因此重复删除。
历史 attribution verifier 运行前须按该目录 README 和 manifest 恢复原路径，
验证成员长度和 SHA，不得覆盖现有文件。清理不构成第三阶段验收通过。

随后 `stage3-cleanup-20261115-v2/` 完成第二批无损归档：Go chunk-pipeline
attempt-2 的 4 份 SQLite，以及 TS type-view-integration 的 10 个 exe 和
24 个对象文件，原件共 5,885,197,973 B。ZIP 为 779,039,643 B，扣 ZIP 后
净减少 5,106,158,330 B，约 4.76 GiB；未扣新增元数据，非物理分配实测。
93 份冻结元数据中的 5,182 个唯一绝对路径与候选及候选目录均零交集，
包括最新 Program v5 的 preparation/check 和完整 Go modfile-2 生命周期。
执行前后空闲检查、路径及重解析点、sidecar、锁、原件与 ZIP 逐成员摘要
核验通过，38 个原件均已删除；脚本、日志、报告、响应文件和 gz 保留。
ZIP SHA-256 为
`4460b5876765c4a13e974599255eec69ca3844c225c9ed29790f46b7ae85eb02`，
执行报告 SHA-256 为
`b0fc0b2394b64a119d47ae14b793bb52d13ea22d80e69ba386feb6905d726fd2`。
独立重新打开 ZIP 后，38 个成员、原件不存在及 93 份元数据绑定全部通过。
再扣本批全部新增控制文件和独审报告，净减少 5,106,084,234 B，约 4.7554 GiB；
独审报告 SHA-256 为
`22d0714f2ae1187dc5d1ba602a158f721cd005619f910bae128063bb393f8963`。
历史校验器仍须按该目录 README 与 manifest 恢复精确原路径后运行；
不得直接重跑冻结构建脚本覆盖旧日志和二进制。完整第三阶段仍为 false。

旁置 modfile 小夹具和新 helper 构建后，清理本轮两个独立 `gocache`
目录，共 3,330 个文件、166,518,841 B；这是文件长度合计。
删除前核对工作区内解析路径、祖先及后代重解析点、精确数量与长度、逐文件
独占打开，CIM 的 425 个进程中没有 Go 编译器或 helper。删除后两个目录
均不存在，新 helper 和 3 份测试记录的摘要不变；固定 seeds 未清理。

2026-11-14 再清理 Build9 链接前曾从归档恢复的 172 个共享对象文件，共
359,081,790 B，复用原 `stage3-cleanup-20261113/objects.zip`，未新增归档。
执行前逐成员核对归档长度及 SHA、当前对象、恢复记录和冻结 manifest，
核对规范路径、祖先重解析点和闲置构建进程；所有对象禁止并发读写，删除后
关闭对应句柄再检查缺失。独立后置核对确认 172 项目标均不存在，178 项保留
文件的长度及 SHA 未变，包括最新程序、Build9 runner、原归档及元数据。
报告 `reclean-restored-objects.result.json` 的 SHA-256 为
`51a42b2ad92b5bfb17d7cc1233c938a026efe3756de80592b79d55f97ea467a1`。
控制台 ordered dictionary 投影的四项 null 没有用于判定成功或触发重试，
成功结论来自原报告及独立逐路径核对。此处字节为删除文件长度合计，
未扣新增脚本和报告，也不重复计入此前那批唯一文件数。
重跑依赖这些对象的历史构建或 verifier 前，须先从原 ZIP 恢复并逐项验证；
本次没有删除源码快照、原始 TS 前缀和失败捕获证据。

最终 runner 的 Go 生命周期补验后，`attempt-5/cleanup-v2/` 按经独审的实际
seal 清理本轮 34,249 个文件、1,634,111,898 字节：源码及 `.git` 副本
17,305 个、239,142,119 字节，module cache 10,965 个、783,198,396 字节，
build cache 5,979 个、611,771,383 字节；temp 原本为空。目录保留，字节为
普通文件长度合计。三份数据库、facts、state/stages、最终 runner 和构建测试
证据、原始快照/Git/seeds 及失败记录均保留，33,031 份留存文件完整摘要不变。
执行 exit 0、`completed=true`；独立核对 journal 恰有 34,249 个唯一记录，
精确覆盖候选集，候选路径全部不存在。报告为 2,639 字节，SHA-256
`ca85a0213d6709a14c21b8cbc7a17f0f5317c0dc38f0ee44a7ba1d42c6e435cf`。

此前 `attempt-5/cleanup/` 的首次 seal 因空 temp 求和在严格模式下访问缺失的
`Sum` 属性而 exit 1，未生成 seal、report 或 journal，也未开始删除。
原脚本、计划和错误记录保持原样。v2 只增加显式 Int64 求和并替换 3 处调用，
空、零字节和大整数的纯内存检查均通过，脚本及实际 seal 均经独立审阅。
源码/Git 和 module 副本可从留存原始输入恢复，build cache 新增项可重建；
重跑路径绑定的旧校验器前须先恢复并核验输入。完整第三阶段仍为 false。

next-5 有界验收后，按精确封存清理 35,645 个文件，共 7,470,987,416 字节：

| 类别 | 文件数 | 普通文件长度合计字节 |
| --- | ---: | ---: |
| 独立 Go 依赖源码副本及其 `.git` | 17,305 | 239,142,119 |
| 独立 module cache | 10,965 | 783,198,396 |
| 独立 build cache | 6,879 | 746,342,805 |
| 本轮私有对象文件 | 483 | 117,593,952 |
| 已替代 runner | 13 | 5,584,710,144 |

原 `external-architecture/cleanup/next-5/report.json` 记录删除数量和字节均达到
封存值，但脚本 exit 1、`completed=false`。删除后遍历保留文件时，
`Get-FileHash` 在排除清理输出之前尝试读取仍由脚本自身打开的 `deleted.jsonl`，
触发文件锁错误；journal 随后由 finally 关闭。原脚本、seal、report 和 journal
均未覆盖，未再次删除。原 report 为 134,598 字节，SHA-256 为
`371ca60603ddff18a0907200c5e1969617e0fd531c04b367854167217bb83c3b`。

经 0 项发现的独立静态审查后，另行只读后置验证实际 exit 0：
35,645 个候选路径全部不存在，journal 恰有 35,645 个唯一删除记录且完整覆盖
候选集，长度合计与 seal 相同。35,142 份保留文件逐项完整摘要通过，实际清单
精确相等，包括 171 个共享对象；30 个 acceptance 绑定均通过，相关进程为零。
当前 `8977be35…ab5295d` runner、全部 20 份 SQLite、next-4 未完成记录、
原始源码快照、Git、module/build seeds 和审计证据继续保留。
独立结果 `handles-binding-review/cleanup-next5-postverify.json` 为 1,811 字节，
SHA-256 为
`cd5c1824cae06082524bc0226639f0fdd69b2670245c63958d7b8d5400e7bfaa`。
它确认最终状态，不改变原失败报告或原退出码。

该批目录仍保留，所报字节为删除的普通文件长度，并非物理磁盘分配实测。
重跑依赖已退休源码、缓存、对象或程序的历史构建、验收和 whole 脚本前，须按
保留源码/Git、命令、metadata 及原 seeds 恢复布局并验证重建输入；不能直接
重跑旧校验器。字节相同程序重建和完整传递工具链仍未证明，完整第三阶段验收
仍为 false。

Registry ownership 验收后清理本轮 468 个对象、红测程序及原始逐单元元数据，
共 470 个文件、541,280,264 字节。`units.json` 无损压缩为 67,459 字节 ZIP，
往返长度和 SHA 相同，净释放 541,212,805 字节。当前 runner、原始红绿日志、
源码绑定与旧验收记录继续保留，18 份留存内容在清理时摘要不变。
删除前核对工作区内规范路径、祖先重解析点、活动进程、对象白名单和独占访问；
明细见 `export-scope/ownership/cleanup-report.json`。重建需先恢复编译元数据
并重新生成已删除对象；现有 source/log verifier 不依赖这些中间文件。

本轮 partial 缓存验收另清理 113 个已精确恢复的私有 TypeScript 文件，
19,119,252 字节及 1 个空 lib 目录；空 typescript 根目录保留。复用原有
`stage3-cost/typescript-tool.zip`，113 个成员逐项比对长度及 SHA，没有新增
归档。删除前核对规范绝对路径、祖先重解析点、独占访问及进程命令行中的克隆
引用；226 份留存文件摘要不变，包括 producer 原始 facts、lexical 缓存、
native 小夹具和原安装。记录在 `partial-cache/cleanup-report.json`。
报告中的 Verified 和删除清单已复核；控制台 ordered dictionary 投影为 null
的输出另行记录，没有据此重复删除。旧输入绑定描述测量当时身份，恢复副本前
不能直接重跑依赖已清理路径的 producer verifier。

依赖补验后清理 116 个文件、3,149,118,612 字节：3 份已完成对照的 native
数据库及 113 份私有工具副本。工具副本无损归档为 3,366,153 字节 ZIP，
113 个成员逐项往返核对长度和 SHA，扣除 ZIP 净释放 3,145,752,459 字节
（不扣新增元数据）。199 份留存内容的摘要一致，包括全部原始事实、日志、
脚本、原安装工具及此前 5 份关键数据库；未删除固定源码副本。首轮脚本因
PowerShell 数组 Clone 取值冲突在删除前停止，116 个目标全部保留；原脚本、
计划和错误记录保留。v2 逐项取值并在计划阶段验证白名单后执行，独立后置核对
116 个目标均不存在。记录见 `stage3-cost/cleanup-report-v2.json`。
ZIP 可恢复工具，未归档的 3 个数据库须按保留流程在新输出目录重建，不能直接
重跑依赖已清理路径的旧 verifier；历史输入绑定描述测量当时身份。

宿主声明另清理 589 个展开文件、3,643,574 字节，33 份原留存内容 SHA 不变，
包括 4 个原始 tgz；报告更新前原文也另存。逐项归档成员比对、规范路径和祖先
重解析点、进程及独占访问检查均通过。声明可按清理计划从 tgz 精确恢复，
不需要执行包代码；恢复后须再核对逐文件长度和 SHA。

磁盘消费者独立审阅后，19 份原始反例共 61,037,316 字节已无损归档为
2,146,821 字节 ZIP，逐成员往返核对后删除原文，净释放 58,890,495 字节。
20 份留存内容在清理时 SHA 不变，旧封存和报告原文副本保留；当前报告及新封存
另行记录清理状态。重跑负例回放前须按 `disk-ledger/negative-archive-plan.json`
恢复原名并逐项核对 SHA，原 ledger、baseline 和生产源码没有改动。

本轮 TS 及共享路径终验后清理 476 个文件、8,449,897,969 字节，包括 8 份
已完成对照的冗余数据库、467 个对象文件及逐单元元数据。789,943 字节的
`units.json` 已无损压缩为 63,155 字节 ZIP，核对解压内容 SHA 后删除原文，
净释放 8,449,834,814 字节。当前批次保留 native-v3、ts-seq-v3、Go-only、
Go+TS spill 和失败的 ts-seq-v2 共 5 份关键数据库，清理后摘要均未改变。
删除前核对工作区内规范绝对路径、祖先重解析点、活动进程、13 个数据库的独占
打开及待删 SQLite sidecar；逐项记录长度和 SHA，删除后复核目标已不存在。
20 份当前审计报告、初版失败报告、输入绑定及原始日志保留；
`final/final-v3.audit.json` 的 7 项封存门全通过。清理明细见
`local-target-integration/cleanup-v3.json`，编译记录仍不等于完整工具链可复现证明。

此前 Go schema 2 验收清理 22,622 个文件、15,365,534,412 字节，包括 13 份
已经完成对照的冗余数据库、Go 构建缓存及重复事实缓存。当时整仓数据库只保留
`snapshot-native-seq.sqlite` 和 `final-go-seq.sqlite`。清理前核对绝对路径、
重解析点、活动进程和 SQLite sidecar，删除后核对不存在。
终审又清理 5 个无项目摘要的孤立 ADR 附属库，以及只读检查生成的 10 个空
WAL/SHM 文件，共 266,240 字节；原生进程检查和逐文件独占打开均通过。

配置发现集成复验后另清理 1 个旧程序和 2 个重复数据库，共 435,185,152 字节。
删除前核对解析路径、祖先重解析点、宿主进程、独占打开及 SQLite sidecar，
删除后复核保留产物哈希；最新程序、数据库和文本证据保留。

新 catalog 的 24,502,607 字节原始 JSON 已无损压缩为 589,071 字节，
核对压缩往返、原始摘要、路径及独占访问后删除原文，净释放 23,913,536 字节。
原文可由 `context-catalog/archive.mjs restore` 精确恢复；依赖原文的旧脚本
不能直接重跑。原始运行日志、成对事实输出和输入绑定继续保留。

本轮依赖校验复验后清理 938 个文件、231,705,634 字节，包括首次超时构建的
466 个中间文件、成功链接后的 465 个对象文件、6 份冗余小型对照数据库和
1 个测试缓存文件。清理前核对 workspace containment、祖先重解析点、相关
宿主进程、逐文件独占打开及 SQLite sidecar；删除后 34 项保留文件的摘要
均不变。完整 runner、日志和证据保留，未删除固定 Magpie 源码。

稀疏布局实验后清理 10 个文件、859,639,298 字节，包括两份已被当前 runner
替代的旧测试程序及可由实验脚本重建的夹具。删除前检查了工作区内绝对路径、
重解析点、活动进程和独占访问，删除后 40 项保留文件的哈希不变。
最新生产程序、完整 runner、编译对象缓存、源码快照和原始审计证据继续保留。

上下文观测验证后又清理 932 个文件、967,165,318 字节，包括 465 个对象、
对应逐单元记录和两份旧测试程序。逐单元 JSON 已无损归档为 395,158 字节的
ZIP 并逐项比对长度及 SHA-256；当前 runner-v3、原始日志和事实保留。
清理前核对工作区内解析路径、祖先重解析点、相关编译/runner 进程及独占打开，
清理后 44 项保留文件摘要不变。CIM 在沙箱不可用，此批进程检查使用 Get-Process。

真实整合另清理 26 个文件、34,053,293 字节、2 个 junction 及 18 个空目录。
逐项删除前核对绑定、进程及独占访问；junction 只删除链接自身，未递归目标。
14 份小型夹具源码已归档并复算摘要，61 份原始事实、日志和证据摘要不变。
首次清理结果的字节汇总因 ordered dictionary 为 null，保留原记录并另写
`real-helper-cleanup-verification.json` 按逐文件长度独立求和，未覆盖失败记录。

独立 JS 审计通过后清理 14 个小型夹具和旧缓存文件、73,758 字节及 11 个子目录。
13 份小文件已无损归档，3 份原始 evidence 保留；10 项保留文件摘要不变，
进程、祖先重解析点及 24 次独占打开检查均通过。

类型投影整合后，另清理 C 红绿程序及夹具 5 个文件、11,706,564 字节。
native v4 清理 930 个对象及逐单元记录、109,561,460 字节；465 份编译元数据
已无损归档为 396,635 字节 ZIP。真实 helper 验证又清理 34 个数据库、缓存
及夹具文件、20,703,364 字节、2 个 junction 和 16 个空目录，43 项保留摘要
不变。替代关系核对后，删除旧 runner-v3 和旧 UBSan 程序，共 434,641,920
字节；当前 runner-v4、原始日志、事实、输入绑定及审计证据保留。
这些批次合计删除 971 个文件、576,613,308 字节。各批均核对工作区内路径、
重解析点、活动进程或独占访问及保留产物哈希，未删除 Magpie 源码快照。
运行时宽度审计完成后，再删除同版本 x64 对照程序 87,034,184 字节，30 项
保留产物哈希不变；ia32 程序继续保留供上下文核对。合计 972 个文件、
663,647,492 字节。复现宽度实验前须按原摘要恢复 x64 exe，不能直接重跑
依赖两个程序的 `prepared.json` 验证。

已删除 26,624 个可重建的缓存、测试临时文件和冗余产物，合计 10,075,007,876
字节，为前一轮 schema 1 验收清理记录。其中含 8 份已完成对照的冗余 SQLite、
Go 构建/解包缓存和 TS 原始 AST
分类大文件；用户原始缓存及 Magpie 文件未改。删除前核对了工作区内的绝对路径、
重解析点、活动进程及 SQLite sidecar。

保留 `.tmp-compiler-rollout/audit/` 的完整 validation/pair JSON、原始哈希样本和
独立审计报告，以及各次运行 metrics/stdout/stderr、输入 manifests、两个容量决策
原型的紧凑证据。保留同源码副本、当前二进制及 native Go 事实缓存，供后续容量
修复复现；这些均被忽略，不作为源码交付提交。
