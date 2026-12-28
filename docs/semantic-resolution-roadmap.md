# Magpie 解析缺口的批量治理方案

日期：2026-11-10。状态：四阶段首批实现及组合验收完成，范围和限制见末尾验收记录。保留现有原生 C 索引管线和轻量解析默认路径。

第三阶段整仓扩展的最新证据见 [Magpie 编译器事实整仓验收](magpie-compiler-rollout.md)。
Go schema 2 已在完整整仓输入上提供有界部分增强：218 个包变体中 94 个成功，
472 个文件的全部实际变体成功，接收 35,587 个去重事实站点。36 个 ill_typed、
88 个预算后未处理的包变体仍明确保留；TS 单个推断 Program 的内存限制尚未解决。
完整编译器覆盖仍未放行，首批小仓库验收不替代整仓的事实、缓存及依赖失效验收。

当前实现保留包片段的局部身份，由 native 验证原始字节、摘要、成员及声明跨度，
不对相似 JSON 合并类型。文件必须所有实际测试变体成功且证据一致才采用事实。
partial 强制原生完整规划；成功片段复用不冒充 native NOOP。审计发现并修复了
schema 1 缓存绕过 schema 2 严格导入检查的情况，递归包键现在包含 schema。

同源码相对原生新增 19 个精确内部目标，1,105 个未知类站点识别为外部，撤回
125 个旧内部目标：16 个纠正为外部、99 个既有声明身份碰撞、10 个类型转换。
新增、撤回及 8 个嵌套调用恢复点已独立审计；语义相似边变化不计为调用收益。
最终 Go helper 冷/暖为 37.44/24.29 秒，含完整后代进程的成本。依赖实验实际
3 个包重建、91 个复用，重复及恢复均为 0/94；最终 seq/par/spill、依赖
existing-DB/fresh-full、恢复和缺工具的严格全图对照均通过。详细 gate、精确
二进制 SHA 和已知限制以整仓验收文档为准。

## 决策

从“给每个未解析调用打补丁”转为“补齐产生一类调用的语义事实”：

1. 校准诊断口径，获得完整计数和可复现的站点基线。
2. 从声明和工具链生成库类型元数据，先解决共用的类型来源与传递。
3. 按需引入 Go、JS/TS 编译器事实，投影到现有 registry，不替换整个索引器。
4. 动态回调做有界传播；SQL 按方言和语法结构单独验收。

质量目标是确定调用正确、外部边界可识别、未知原因明确。动态目标不以清零为验收目标。
每阶段独立验证和交付，先完成收益与成本试点，再扩大语言或依赖范围。

## 方案提出时的基线

Magpie generation：`2026-11-09T13:31:58Z`；store：`u559fb7c3c94c3573g1`；coverage：27。
7,325 个文件，94,159 个节点，565,645 条边。

| 已记录诊断类别 | 数量 | 应解决的问题 |
| --- | ---: | --- |
| external_dependency | 222,191 | 说明已知外部符号与实现源码的边界 |
| unresolved | 57,753 | 确定缺少类型、声明、导入上下文还是内部解析能力 |
| dynamic_callable | 33,093 | 区分可证明的值传播与运行时选择 |
| 合计 | 313,037 | 记录数，不等于代码缺陷数 |

存在 102 个文件的诊断截断，以上为记录下限。共有 312,848 个不同 path/span/origin 组合，
因此记录数也不能直接当成唯一调用站点数。记录的 parse_partial、parse_unusable、skipped
均为 0，这只能说明未报告这些问题，不能证明结构提取完整。
这些是当前分类结果，尚未逐站点复核；外部分类准确性也必须纳入抽样。

按路径粗分的普通未解析：测试 42,500，非测试且非夹具 14,840，testdata/fixtures 413。
这不是代码用途的人工审定，也不是“14,840 条都属于内部符号”；其中还包括外部声明缺失。
测试继续索引与验收，单独报告分布。

最集中的两个普通原因是 unknown_receiver_type 27,733 和 method_not_in_registry 25,656。
单是外部 `testing.*` 就有 84,776 条，无法把总量下降等同于内部调用解析改善。

基线来源：semantic v27 的 Magpie generation 与对应 store 的只读分组查询。
历史临时日志已按用户要求清理；扩展名和路径分类属于方案调研结果，后续以新生成的完整计数复核。

## 已抽样确认的根因

| 真实调用 | 已核对源码中的类型来源 | 批量修复方向 |
| --- | --- | --- |
| req.Header.Set | http.NewRequestWithContext 返回的 Request | 多返回值、字段声明及 import 身份 |
| rec.Body.String | httptest.NewRecorder 返回的 ResponseRecorder | Body 字段到 bytes.Buffer 的类型链 |
| w.Header().Set | 显式 http.ResponseWriter 参数 | 接口方法返回类型到 Header 方法 |
| gjson.GetBytes(...).String | 明确 import github.com/tidwall/gjson | 第三方声明与返回类型 |
| url.pathname.startsWith | new URL(route.request().url()) | URL 字段类型；startsWith 已在现有表中 |
| route.fulfill | Playwright 导入、serve 回调、page.route 消费端 | 库声明及间接回调参数传播 |
| document.querySelector | page.evaluate 内的页面回调 | 浏览器环境全局值与执行域 |

核对范围：Magpie 的 internal/upstream/upstream.go、internal/sessions/calls_grok.go、
internal/redact/argstail_test.go、internal/update/download_h1_test.go，
以及 internal/gui/tests/account-every-reset.test.cjs、agent-expand-steady.test.cjs。
均检查过 coverage 并读取有关源码；这些样本不是所有热点的完整审定。

## 交付一：完整计数和证据口径

入口：`src/pipeline/pipeline.c` 的 unresolved_capture/record 路径及其覆盖报告消费者。
现有收集器保留有界诊断样本，正向 cross-file 证据会覆盖同位置旧 unknown。

- 保留现有样本空间上限；在最终证据合并与站点去重后计数，不能对中间结果直接累加。
- 固定类别和原因的总量完整记录；聚类详细信息采用有界样本或按需导出，不把全部 JSON 常驻内存。
- 分开报告内部确定目标、已识别外部声明、待解析调用、动态目标和语法提取缺口。
- 同时记录调用总数、引用数、分析上下文、工具不可用及预算截断，避免缺分析也显示成功。
- 站点身份使用 repo-relative path、source hash、byte span 和 source_origin；附 generation 与语义版本。
- 对同一站点比较状态迁移：补出内部边、识别为外部、仍未知、变成错误边。
  分类调整带来的下降与新增解析能力分别报告。

验收：超过当前样本上限的夹具仍有完整分类总数；同位置旧 unknown 与新正向结果只计最终状态；
串行、并行及增量使用一致口径。保留旧字段兼容，新增字段明确完整性，避免静默改变消费者含义。

## 交付二：可重现的库声明元数据

复用 `CBMTypeRegistry` 及已有 shared registry / per-file overlay。
不是给每个 API 再加手写规则，而是补足声明中的全局值、字段、签名和类型关系。

- Go：从明确版本与构建上下文的工具链生成 stdlib 事实，首批覆盖
  net/http、httptest、bytes、error 相关类型链及现存 CSV 签名缺口。
- JS/TS：从固定版本的 ECMA/DOM 声明，以及项目实际解析的 Node、Playwright 声明提取事实。
  保留 global value、继承、字段、重载、泛型和回调参数，不按变量名猜类型。
- 区分 Node 与浏览器环境；page.evaluate 的页面回调与 page.route 的测试进程回调分别处理。
  不向整个 Node 文件无条件注入 DOM。
- 每份元数据记录工具/包版本、平台与生成协议；生成产物可重复验证。
  随默认程序发布的快照不要求用户安装 Go/Node；项目特有声明允许后续增强。
- 首期外部身份存入解析证据即可，不为每个依赖构造完整源码图或强行新增外部实现节点。

验收：上表中的确定类型链可由声明事实解释；外部符号不再被误当同名仓库实现。
允许 ordinary unresolved 转成已识别外部，但不把这类迁移算作新增内部 CALLS。

## 交付三：按包/项目导入编译器事实

这是可选增强层，工具不可用时仍运行现有原生解析。先试点 Go，再展开 JS/TS。
不建设通用插件平台或同时接入多个语言服务器协议。

Go 接入：

- 在 full sequential、parallel、incremental 的 cross prepare 之前统一准备包事实；
  `cbm_go_build_cross_registry` 仍负责封存共享 registry，worker 只读消费。
- Go helper 对一个构建上下文批量执行
  `go list -deps -e -export -compiled -test -json`，发现所选包、依赖和测试变体。
  自有 roots 使用标准库 `go/parser`、`go/types` 检查，依赖通过编译器 export data 导入，
  不默认加载全部依赖的 typed syntax，也不额外引入 `x/tools`。
- 导出包 globals、结构化字段/签名/类型身份及调用站点的 Types/Uses/Selections/Instances。
  不把类型转成字符串后再由调用文件的 import map 猜原始声明身份。
- 检查各包 Errors/IllTyped；不同 Load 的类型对象不得直接混用。
  静态接口方法和 func 变量的类型事实不等于唯一运行时实现。

JS/TS 接入：

- 对实际 tsconfig/jsconfig 项目建立 Program；无配置项目显式记录推断的文件与环境范围。
  导出 receiver 类型、签名、上下文参数类型、声明位置及 any/unknown 状态。
- 固定 adapter 与受支持的编译器 API 版本；不能假设任意 TypeScript 版本接口一致。
- TypeScript 的 UTF-16 位置转换为原始 UTF-8 byte span，覆盖中文、emoji、BOM、CRLF。
- 不执行项目代码、插件或测试，不自动安装依赖。

事实合并与缓存：

- 内部目标必须映射到 discovery 已收录的规范路径，匹配源码 hash 与准确 span 后才连接现有节点。
  禁止按显示名称或短名匹配；不同根目录、`.tmp-rebase-*`、不同 generation 的事实不能混用。
- 缓存包括 schema/adapter/semantic 版本、实际工具链、项目根、配置、源摘要、依赖声明身份。
  Go 另含 GOOS/GOARCH/CGO/tags、测试变体、go.mod/sum、go.work/sum、replace 和 vendor 上下文；
  JS/TS 包含 compiler options、环境声明、lockfile 与实际包解析结果。
- Go 从所属包和 reverse-import 关系确定重算范围；JS/TS 按项目依赖与声明变化失效。
  不能仅靠旧 CALLS 边找消费者，因为旧图中尚未解析出来的调用也可能受影响。
- 无法证明失效范围时重建该上下文。helper 超时、缺依赖、类型错误或版本不支持时报告降级，
  不复用过期事实。默认不下载工具链或依赖，保留项目实际 vendor/mod 模式。

验收：跨文件 private globals、字段声明文件的 imports、build tags、测试变体与外部包身份正确；
同一快照的全量/增量、串行/并行结果一致。增强每包/项目批量运行，禁止每文件启动 helper。
测冷启动、热缓存、失效重算的时间与峰值内存，再决定扩大范围和性能预算。

## 交付四：动态调用与 SQL 分别收敛

动态调用：

- 可证明的闭包身份、不可变别名、返回值与实际参数之间，做有预算的约束传播。
- 必须覆盖真实链：serve factory 返回 closure，再经变量/传参传给 page.route。
  不能假设 TypeScript 自动把消费端上下文逆向推回未标注的独立 factory。
- 多消费端冲突保留并集或 unknown；可变属性、接口分派和 prototype 修改不能因查到签名就变成确定边。
- CALLS 仅表达已证明的内部调用；函数引用沿用 CALL_REFERENCE。
  可能目标与理由单独保留，不混入确定边的数量与遍历。
- 控制候选数、传播深度、时间与内存；超预算保留可解释的缺口。
  第一阶段不建设全语言 SSA、全程序指针分析或运行时 trace 采集。

SQL/其他语法：

- 先按实际使用的 SQL 方言与版本建支持矩阵，不承诺所有 SQL 方言。
- 用合法和损坏 SQL 对照 corpus 验证 CREATE/ALTER、trigger body、default expression、
  table/column references 及相邻语句恢复；断言提取的实体/关系和准确 span。
- 方言 grammar 能表达的结构优先修 grammar；容错 recovery 仅做有边界的恢复，
  不继续扩成另一套隐藏 SQL parser。
- parse ERROR/MISSING 数量与结构提取覆盖分开报告。
  “没有 ERROR”与“删除错误节点后有几个节点”都不足以验收。
- SQLite 可用 prepare 验证相应合法样例的语法接受性，不执行业务 SQL；
  名称绑定和提取结果仍由 corpus 断言验证。其他方言使用各自的语法依据。

这一交付可与库元数据并行推进；SQL 完整性不由 Go/TS 类型检查器解决。

## 首批范围与放行条件

首批只做计数、Go HTTP/httptest/bytes/error 元数据、JS URL/DOM/Playwright 类型链；
紧接 Go 包事实试点。SQL 从当前 SQLite corpus 独立推进。
其他语言暂不扩展；新增抽象或依赖必须由试点缺口证明需要。

| 验收维度 | 放行条件 |
| --- | --- |
| 准确性 | 固定正例与误连反例通过；已知 `.tmp-rebase-*`、遮蔽、分支和闭包误边保持为 0 |
| 真实收益 | 在同一源码快照比较准确站点；分类迁移与新增内部边分别列出 |
| 抽样 | 热点聚类与非测试路径分层抽样，固定选样规则；发现误连先修策略再扩量 |
| 一致性 | 相同上下文的 seq/par、full/incremental 对照一致；不同上下文分别报告 |
| 降级 | 缺工具链/依赖、坏语法、超时、缓存失配均可复现并明确报告 |
| 性能 | 默认轻量路径不启动外部进程；增强批量运行；记录时间、峰值内存与缓存命中 |
| SQL | 方言样例的实体、关系、span 与恢复边界通过，不仅检查 parse 状态 |

不预报“消除百分之多少”。先测首批站点真实收益和成本，再制定下一批目标。
最终长期指标是确定内部边的准确性、可识别的外部边界比例及各原因的剩余规模。

## 核对过的实现入口与官方资料

实现入口：
`src/pipeline/pipeline.c`、`src/pipeline/pipeline_incremental.c`、
`src/pipeline/pass_lsp_cross.c`、`src/pipeline/compiler_facts.c`、
`src/pipeline/compiler_runner.c`、`src/store/call_sites.c`；
`internal/cbm/lsp/go_lsp.c`、`internal/cbm/lsp/ts_lsp.c`、
`internal/cbm/lsp/type_registry.h`、`internal/cbm/lsp/generated/go_stdlib_data.c`。
有关文件检查过 coverage；报告的 partial 范围及本方案所依赖的入口已读源码补验。

官方资料：

- Go packages：`https://pkg.go.dev/golang.org/x/tools/go/packages`
- Go types：`https://pkg.go.dev/go/types`
- Go 构建/模块/工具链：`https://pkg.go.dev/cmd/go`、`https://go.dev/ref/mod`、`https://go.dev/doc/toolchain`
- TypeScript Compiler API：`https://github.com/microsoft/TypeScript/wiki/Using-the-Compiler-API`
- JS 类型检查：`https://www.typescriptlang.org/docs/handbook/type-checking-javascript-files.html`
- Playwright 执行域：`https://playwright.dev/docs/evaluating`
- Tree-sitter corpus：`https://tree-sitter.github.io/tree-sitter/creating-parsers/5-writing-tests.html`

## 实施与验证状态

截至 2026-11-10，已接入完整 `call_summary` 和磁盘逐站点存储，覆盖全量、增量及
串行、并行、spill 路径。`scripts/compare-call-sites.py` 按 generation、语义版本、
原始源码 SHA 和站点身份导出、比较；源码变化、无位置站点和目标变化不直接计为改善。
Python 自测 15 项通过；实际 Go/TS 数据库此前 8 次导出及 6 组同源码对照一致。

Go 库声明和 JS/TS 环境声明已有生成器及快照，本轮只读重现检查均通过。
Go 快照记录 Go 1.27.3、linux/amd64、36 个包根、2,344 个函数和 396 个类型；
JS/TS 快照记录固定声明包版本、声明闭包 SHA、145 个类型和 141 个成员。
可选 Go/TS helper、C runner 和调用证据
投影已经接入，缺工具、坏输出、超时、缓存失配会明确降级。编译器结构化 `types`
已投影至只读 shared registry 和本文件 overlay；逐调用点签名、接收者和回调上下文
可供原生 walker 消费。Go 支持按声明参数顺序实例化 TEMPLATE/ALIAS 字段、方法返回
及嵌入类型，保留精确 QN、歧义和动态分派边界。registry 合并失败时报告明确降级，
已验证的精确调用站点仍可保留。

真实试点使用两个小仓库，各运行冷、暖串行及暖并行、spill，共 8 轮。
Go 每轮 5 个调用站点：内部 2、外部 1、动态 2；TS 每轮 3 个：各 1 个。
源码 SHA、站点分类和目标一致，只有冷暖运行的缓存命中元数据不同。
记录的 native runner 峰值为 Go 44.9–46.0 MiB、TS 40.2–41.6 MiB，
尚未计入 helper 子进程，不能据此宣称整体内存预算达标。

TS helper 已按实际配置调度多个项目，独立缓存 typed facts，并在合并时重映射局部 ID。
缓存复用前重新解析配置、校验依赖和正负文件探测；共享站点按上下文一致性合并。
自测覆盖局部源码、引用库、新增遮蔽模块、包声明、lockfile 和损坏缓存的失效。
Go 包级事实缓存及 reverse-import 失效已完成真实 native 组合试点，结果如下。

native live NOOP 已重新验证 helper 状态、依赖 key 和 context；helper 开关、降级状态
或依赖变化阻止旧 NOOP。稳定 Go 构建上下文与 package membership 下，包 key 差集
通过 `package_files` 进入原生闭包；依赖变化的预检快照会重绑定到新声明，避免重复
启动 helper。membership、工具链或构建上下文变化仍保守地完整重建。

真实 Go 试点包含 6 个 Go 文件、6 个包/测试变体及本地 replace 依赖，全程不下载。
暖运行确实进入 live NOOP；独立包修改重算 1 个文件，leaf 修改重算 5 个反向文件，
外部依赖单独修改在源码 manifest 未变时也重算 5 个文件。最终局部与 fresh-full 的
6 个调用站点、7 个文件计数和全部 37 条图边一致：5 个内部调用、1 个外部调用，
没有 unknown 或把外部包误连为内部的调用。独立包修改只改变该包的节点 ID；
leaf 修改保留独立包 ID。依赖单独修改时受影响节点 ID 数值未变，不以 ID 变化
冒充重算证据；使用实际 route、包 key 差集和全量对照确认。

| Go 真实 native 试点 | 本机观察时间 | 主进程峰值工作集 | 进程树采样峰值 |
| --- | ---: | ---: | ---: |
| cold | 13.52 秒 | 48.30 MiB | 241.93 MiB |
| warm NOOP | 4.87 秒 | 28.93 MiB | 82.80 MiB |
| 独立包修改 | 9.02 秒 | 59.94 MiB | 90.71 MiB |
| leaf 修改 | 9.04 秒 | 60.36 MiB | 92.36 MiB |
| 外部依赖单独修改 | 9.35 秒 | 61.89 MiB | 84.35 MiB |
| fresh-full | 12.99 秒 | 48.50 MiB | 81.97 MiB |

这些是同机存在其他验证负载时的单次观察值，不是隔离性能预算结论。Windows 进程树
每 20 ms 请求采样，可能漏掉短峰值，并可能重复计算共享页；每轮观察到一个 helper
PID 不等于穷尽启动审计。精确的预检复用次数由 native marker 回归验证。live NOOP
保留先前落库的 helper cache 诊断，不能把其中 `cache.hit` 当成本轮 helper 结果。

### 最终组合验收

真实回调试点暴露的 module caller 缺失、Windows `long` 预算乘法溢出和预算耗尽后
恢复为无限预算已修复。审计还修正了 TS 导入值身份、具名函数体、词法遮蔽、
import-equals 空节点，以及 Go 分组 globals、函数别名、泛型替换和局部类型遮蔽。
串行和并行共用服务分类逻辑，被拒绝的名称候选不能提供内部服务身份。
workspace 的 `index.ts` 导入复用声明已有作用域，正例要求精确导入解析，缺失
`dist` 的反例保持不绑定。最终差异审计还修正 JS grammar 将异步 `await (...)`
看作调用的情况；同一入口阻止伪调用和伪回调引用，同时递归保留操作数中的真实调用。
合法的非 async `await` 标识符与成员方法保留。未恢复短名猜测。

最终测试使用 UBSan runner，相关测试进程均正常退出，未报告 sanitizer 错误。
分批结果存在重叠，下面不能相加为独立测试总数：

| 验收范围 | 结果 |
| --- | --- |
| 主组合批次 | 905 passed，24 skipped |
| 最终 pipeline / parallel | 469 passed、1 skipped / 91 passed |
| compiler integration 和跨语言引用契约 | 41 passed |
| TS、词法、参数和引用完整回归 | 最终 TS 358、词法 35、参数 34、引用 85 passed |
| Go 完整回归 | 87 passed |
| C、parse、extraction 回归 | 1,448 passed |
| Kotlin 夹具回归 | 5 passed |
| 前端、类型检查、比较器 | 128 项通过，两份 tsc 通过，Python 15 项通过 |
| helper 自测及声明快照逐字节重现 | 通过 |

最终主组合与 pipeline 已在相同生产源码上重跑；parallel、跨语言契约、Go、C 和前端
等未受最后 await 过滤影响的路径沿用各自最近一次完整验证。
最终 production 构建和 `--version` 启动通过。最终回归 runner SHA256 为
`7b2d2bb33f82ce30263026260f40819e9224e924eb9c0894b87e752eb5d3507c`，
production SHA256 为
`ad63c3b68603b2dd8728031b3bf89de6ac6f5da614e8bc048c26e07293e36dfd`。
这些 hash 标识本机验收二进制，不代表跨平台可重现构建。
真实试点、Magpie 和主组合使用同一生产源码的验收 runner，SHA256 为
`d1cbc47038f0ccfb1d7f58853738411b99fdab2364c973721a0fb5f66c48bcc1`；
与最终回归 runner 的差异仅为 TS 测试夹具断言调整。

真实回调 seq/par/spill 对照覆盖 56 个文件、15 个选定站点，确定的 3 条 CALLS 和
2 条 CALL_REFERENCE 一致，未发现误连。真实双 TS Program 的最终组合包含
26 个调用站点、878 条图边；fresh seq/par/spill 一致，warm 确认走 live NOOP，
缺失编译器时明确 degraded 并与原生 fallback 一致。NOOP 保留的旧 cache.hit
诊断不作为本次命中证据。

### 同源码 Magpie 验收

最终 generation 为 `2026-11-10T09:01:18Z`，语义版本为 30。
串行和并行的 7,421 个文件、718,341 个调用及引用站点、95,883 个稳定节点、
566,096 个规范化边分组，双向差集均为 0；所有源码 SHA 匹配。
边分组使用稳定源目标及属性归一化，不能与未经归一化的历史边总数直接相比。
其中引用为 7,459 个，调用分类如下：

| 分类 | 调用站点数 |
| --- | ---: |
| internal_resolved | 182,340 |
| external_dependency | 301,736 |
| dynamic_callable | 66,782 |
| unresolved | 129,799 |
| unclassified | 30,225 |

`.tmp-rebase-*` 节点和站点均为 0，两个 Go `now()` 与两个 `node:test` 历史误连
红线均为 0。`internal/plugin/host.js` bytes 34679–34814 正确保留为外部
`tls.connect`。按 Go/JS、测试/非测试、内部/外部分层选取的 24 个站点，已核对调用
源码及目标声明，未发现误连；这些样本不证明所有边正确。最后服务逻辑修复前后，
非 Go 的 CALLS、HANDLES、HTTP_CALLS 源目标及属性差集均为 0。

逐站点 before 使用本轮审计开始时的同源数据库，**不是上面的历史 semantic-v27
基线**。源码 manifest 双向差集为 0。共有 184 个已匹配站点新解析为内部目标，
保留内部状态的 182,156 个站点没有目标变化；另有 16,066 个旧 internal 转为
非内部状态，其中 15,497 个改为 dynamic、160 个 external、591 个 unresolved、
2 个 unclassified。这是收紧内部目标证明和分类补全后的变化，不能把总内部边减少
当作解析退步，也不能把所有分类变化计为新增解析收益。

唯一站点身份差集为旧侧 85、新侧 500；没有新侧独有的 internal 站点。
旧侧 4 个是同一 span 已有 `keyPress` internal 之外的 `press` unresolved 别名重复，
另 81 个是原有 JS `await` 伪调用，不是调用丢失。新侧为 Go 19 个 unclassified、
JS 87 个 dynamic 和 394 个 function_not_in_registry。最终修复相对上一验收候选
共移除 846 个 JS `await` 伪站点，其中 765 个是本批扩展回调分析后新显露的记录。
13 个合法 Go `await` 调用保留。诊断受限文件从 1,116 个降至 26 个，但这些数量仅与
本次同源 before 可比。尚未逐一审定全部未知站点。

相对上一验收候选，846 个伪站点之外没有身份增删，函数引用没有增删；其余匹配
站点的 caller、分类、目标、原因和策略均不变。部分文件的 `site_index` 因删除
伪站点顺延，因此不要求该数组序号与上一候选相同。24 个分层样本和 12 个新解析
内部样本的身份与目标均未变，最终沿用已完成的源码审定。

| Magpie 最终运行 | 本机观察时间 | 主进程 OS 峰值工作集 |
| --- | ---: | ---: |
| seq | 135.733 秒 | 1,337,479,168 bytes |
| par | 50.114 秒 | 1,501,376,512 bytes |

这是存在其他验证负载时的单次观察，不是隔离 benchmark；没有包含完整进程树峰值，
不据此宣布跨平台性能预算达标。

### 已知限制

SQLite corpus 的实体、语法引用、CHECK/ALTER span 和恢复边界已验收；FK 与 NEW/OLD
仍是语法引用证据，不代表 schema 绑定的 Column 图边，未覆盖全部 SQL 方言。
Kotlin 的 5 项修正是夹具显式分号调整，不是 grammar 修复。
Go conversion-shaped generic 站点只有 resolved 证据而没有 raw carrier，不生成 CALLS。
动态分派、未知类型和其他语言仍有缺口，本批不承诺全部清零。

Windows pipeline 唯一 skip 是路径不允许双引号；主组合另有 24 个 skip。
本机 private-lock/IPC/cohort 测试仍受 TEMP 父目录 DACL 限制，未修改权限或弱化检查，
不能宣称全仓测试全部通过。旧 artifact DELETE/WAL 整批失败在单项、完整 suite 及
最终组合中均未再复现；本批未改旧 artifact 实现，也未确认其原失败根因。
验收摘要随源码保留，本轮数据库、构建产物和调试日志在提交前清理；没有向 Magpie
安装二进制或推送远程。
