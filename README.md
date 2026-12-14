# XEngine

XTrade 的策略运行与执行服务，原项目名 Wind。解决方案为 `XEngine.sln`，Linux 输出程序为 `XEngine`。构建配置使用 `XENGINE_DEPS`、`XENGINE_MODE`。现有数据库名称及业务配置保持兼容。

## HQMarket 行情客户端

`CBootLoader` 创建并运行 `CTcpClient`，作为 XEngine 到 HQMarket 的 TCP 桥梁。
连接地址通过 `HQMARKET_HOST`、`HQMARKET_PORT` 配置，默认使用
`127.0.0.1:9901`。
XEngine 自身的 TCP、HTTP 监听端口通过 `XENGINE_TCP_PORT`、`XENGINE_HTTP_PORT`
配置，默认使用 `9801`、`9802`，避免与本机 HQMarket 的 `9901/9902` 冲突。

`XEngine/hqmarket/CHQMarket` 使用传入的 `CTcpClient` 管理认证、协议收发和响应回调，
不直接管理 libevent 对象或网络线程；业务请求由
`CHQRequest` 独立组装，再交给 `CHQMarket::SendRequest()`。请求工厂包括
`Subscribe()`、`Unsubscribe()`、`QueryQuote()`、`QueryBars()` 和
`Heartbeat()`，返回类型均为 `CRequest*`。`CHQMarket::SendRequest()` 会接管并
释放传入的请求指针，调用方不要再次释放。

HQMarket 认证 Token 从 `XEngine/ini/system.ini` 读取：

```ini
[HQMarket]
token=replace-with-your-token
```

## XTrader 登录与注册

XEngine TCP 服务兼容 XTrader 的 `auth` / `register` 请求，账号与密码字段分别为
`user` / `password`。启动时 XEngine 连接 MySQL 并自动创建 `table_user`；密码使用
每用户随机盐和 SHA-256 摘要保存，不存储明文。

在运行目录的 `ini/system.ini` 中配置数据库：

```ini
[MySQL]
host=127.0.0.1
port=3306
account=root
password=your-password
database=wind
pool_size=4
```

数据库 `wind` 需要预先存在，配置账号需要拥有建表、查询和写入权限。账号允许
3-64 位字母、数字及 `_-.@`，密码长度为 8-128 位。

订阅股票当日实时行情时，代码和交易所分开传入：

```cpp
hqMarket.SubscribeQuote("600519", market::Exchange::sse);
```

响应仍以 `CRequest` 回调：`cmd` 是 HQMarket 消息类型，`ret["request_id"]`
用于关联请求。`CRequest::GetData()` 返回运行期 `CData` 指针，其中 `type` 标识具体
行情结构，`payload` 是对应 Protobuf 的序列化内容；在线路上分别存放于
`ret["data_type"]` 和 `ret["data"]`。错误响应另含 `error_code` 和 `error_message`。


## XBroker 动态账户

XEngine 通过 `[Broker] host/port/user/password` 连接 XBroker，账号密码认证成功后在会话内存中缓存服务端动态签发的 token，重连优先使用 token，失效后回退账号密码；不读取预配置 token。账户不再使用数字 account_id，而以券商 ID、站点、账号共同标识。策略绑定将这一 tuple 无损持久化为 account_identity；协议仍传递独立的 broker_id、site、account 字段。默认数据库改为 engine_accounts_v2，使用新库，不迁移旧策略绑定。

券商目录和开户/登录请求由 XEngine 转发；Broker 只发布运行期间成功登录的账户。XEngine 在目录发现账户后依次查询资金、持仓、委托和成交，按各类水位衔接推送。断线使缓存失效，恢复查询完成后策略才可使用账户；交易请求不自动重发，不提供一次返回全部账户数据的请求。

配置与集成测试参见同级 XBroker/README.md。三端必须配套升级；账号是字符串，前导零及券商/站点隔离必须保留。


## 交易服务分层

`CAccountService` 仅管理账户身份、目录、登录连接状态、占用计数及退出保护。`IsConnected(account)` 表示账户已经连接，不表示资金和持仓等数据已经同步。账户状态变化通过通知使交易服务立即取消旧同步并失效旧快照；实际柜台连接和会话由 XBroker 管理。

`CTradeService` 保存资金、持仓、委托、成交、同步水位和数据就绪标记，按资金、持仓、委托、成交顺序查询并衔接增量推送，提供 `Snapshot()`、`GetAccount()`、`GetPosition()` 和 `GetOrders()`。`IsReady(account)` 同时检查账户连接和交易数据同步状态；策略启动及报单要求交易数据就绪。交易请求和委托成交通知也由交易服务处理。

`CBootLoader` 独立创建 HQMarket 和 XBroker 两个 `CSession`。账户服务和交易服务借用同一个 Broker Session。`CEngineCenter` 统一注册两个 Session 的响应及连接状态回调，以 `OnRequest` 分发客户端请求，以 `OnBrokerReply`、`OnHQMarketReply` 分别分发柜台和行情消息，通过 `OnBrokerStateChanged`、`OnHQMarketStateChanged` 转交连接状态；业务服务不直接注册 Session 回调。账户服务处理券商目录、账户登录、退出和账户目录请求；交易服务处理资金、持仓、委托、成交、报单和撤单。两者各自管理请求关联、超时和断线完成，Session 负责认证、心跳、重连及响应广播，不再使用独立的 Broker 客户端。账户服务通知终端账户状态，交易服务通知终端资金、持仓、委托和成交变化。

`CStrategyService` 管理运行策略和订单归属，从账户服务申请或释放占用，从交易服务读取快照并报撤单。策略上下文直接借用交易服务查询资金持仓。资金查询等交易数据请求直接路由至交易服务。

Linux 主进程在初始化前屏蔽 SIGTERM、SIGINT，工作线程继承屏蔽设置。专用线程同步接收停止信号并通知 HTTP 循环退出，由启动器结束 TCP 循环。运维时向核实过的 XEngine 进程发送 SIGTERM，等待进程退出，检查日志中的 Service stopped 后再启动新进程。

退出先停止接收请求和策略，停止两个上游 Session 并排空回调，再停止两个服务的刷新任务、完成待响应请求并清除 Session 回调，随后销毁调用方、账户与交易服务，最后释放两个 Session。`CBootLoader` 的成员保持裸指针并显式释放和置空。

系统登录统一使用 `user`：认证请求和成功响应的身份字段为 `user`，`table_user` 的用户名列为 `user`，上游行情登录配置为 `[HQMarket] user`。交易账户身份字段仍为 `account`。不兼容旧用户名字段或数据库列，不迁移旧数据。


## 请求中心与终端行情服务

`CEngineCenter` 负责客户端认证、注册、心跳和消息分发。行情、账户、交易和策略服务均使用 `OnRequest` 接收业务请求、`OnReply` 接收响应或推送；账户请求的用户身份由中心认证后提供。

`CHQService` 管理终端行情查询合并、请求关联、订阅与退订、确认及回滚、行情推送、超时和断线恢复。终端与策略的上游行情订阅统一由 `CHQService` 管理，按证券和通道共享订阅，最后一个终端或策略释放后才退订。订阅归属统一使用 `FmtHQSubID(type, id)` 生成的 `client_id` / `strategy_id` 字符串，终端连接与策略即使 ID 相同也分别记录；两者共用 `CSubscriptionMgr`，只有终端类型参与网络推送。策略仅保留行情事件路由，不持有行情 Session，也不单独恢复订阅。订阅以匹配请求 ID 的上游 ACK 为准；断线清除确认状态，由行情服务统一恢复仍有需求的订阅。行情消息由中心同时交给行情服务和策略服务，不因一方处理成功而跳过另一方。策略交易响应继续由交易服务完成关联与解码，再调用策略服务的 `OnReply` 重载。

BootLoader 显式持有中心和各业务服务。初始化完成并绑定回调后启动 Session；退出先排空终端请求、停止策略和上游 Session，再停止业务任务并清除两个 Session 回调，最后销毁借用方和 Session。

## 内置指标计算

XEngine 已内置 TA-Lib v0.8.3 源码，业务封装为 `indicator/CIndicator`。源码随工程以 C11 编译，直接纳入现有服务目标；无独立 TA-Lib `.a`、`.so` 或安装要求，构建过程不下载依赖。CMake 与 VS 远程 Linux 工程均维护对应编译入口，Linux 链接数学库 `m`。

BootLoader 持有指标运行时，策略服务和均线策略借用它。当前接入 SMA：报价按证券和交易所隔离计算，价格精度先归一化，报单保留原定点价格。窗口范围为 `1 <= short_window < long_window <= 100000`，默认 5/20；仍按报价驱动、限价报单、每次 100 股，不包含 K 线聚合或目标仓位执行。

上游版本、提交、源码包 SHA-256、许可、接口与验证边界见 [指标模块说明](XEngine/indicator/README.md)。此次接入仅静态检查，新增测试源码及构建入口尚未编译运行，Linux Debug/Release 和 VS 远程构建仍待验收。

## 正式程序构建入口

正式程序统一从 Visual Studio 解决方案构建，以 `.vcxproj` 为准。仓库中的 CMake 入口仅用于辅助验证，不作为正式程序构建、发布或验收依据。

打开 `XEngine.sln`，选择 `XEngine/XEngine.vcxproj`，使用 VS Linux 远程构建，配置为 Debug 或 Release、平台 x64；需在 VS 中配置 Linux 连接及工程所需依赖。
正式 Linux 远程构建需要配置生成主机；当前环境未配置，离线构建与测试结果见策略实施记录。

## 双均线交叉策略命名

策略类型为 `dual_ma_cross`，实现类为 `CDualMaCrossStrategy`，中文名称为“双均线交叉策略”。按完成 K 线计算 SMA/EMA，支持 1m/1d、历史预热及数量模式配置；实际执行依赖明确的行情完成标记、价格基准和柜台规则能力。

## 四类策略实施进度

目标设计见 [四类策略综合实施方案](STRATEGY_PLAN.md)，统一采用新策略、配置、协议及存储结构。统一快照及离线执行基础模块的实现、测试入口、接入契约和剩余工作见 [策略实施记录](STRATEGY_IMPLEMENTATION.md)。四类策略、持久化执行入口、退出任务和客户端专用表单已接入；离线测试及正式构建、行情和柜台能力边界见实施记录。

## 智能量化行情

`[AI] enabled=1` 启用行情问答，默认关闭。登录 XTrader 后可在「智能量化」输入「查 600519 的行情」。XEngine 通过现有 HQMarket 报价接口查询，右侧显示行情详情。

要启用证券名称查询和同一证券的追问，构建 XEngine 时在 Visual Studio 项目设置 `XEnginePythonRoot` 为远端 CPython 3.12 安装前缀。该前缀需要包含 `include/python3.12`、`lib/libpython3.12.so` 和标准库。CMake 辅助验证可设置 `-DXENGINE_ENABLE_PYTHON_AI=ON` 与 `Python3_ROOT_DIR`。将仓库的 `python/ai/agent.py` 放到运行目录的 `python/ai/`，用同一 CPython 安装 `python/ai/requirements.txt`，通过服务环境提供 `DASHSCOPE_API_KEY`。可在 `[AI]` 中设置 `python_home`、`python_scripts` 和 `model`。默认运行时目录为 `python/runtime`，模型为 `qwen-plus`。运行时初始化失败或未配置密钥时仍可按证券代码查询。

模型返回查询条件或四类策略草稿参数。XEngine 核对证券目录、查询行情并返回实际数值，策略草稿复用现有参数校验。可依次发送「贵州茅台现在多少钱」和「给刚才那只用日线做 5 日和 20 日双均线策略，上穿买入 100 股，下穿卖出全部」验证行情到草稿的切换。右侧预览包含买入和卖出规则，打开现有编辑器确认后保存为未启用策略。

离线 `market_subscription_tests` 覆盖模型工具提议、证券目录核对、取消、行情数据转换和策略参数校验。

智能选股支持沪深 A 股、突破周期、累计成交量阈值、剔除 ST 和量比排序。筛选依赖 HQMarket 的当日快照及其已缓存的日线，覆盖率和截断数量显示在结果表。对话内可追加条件，也可用结果序号生成策略草稿。

持仓分析使用 XTrader 对话区所选的已连接账户。XEngine 校验账户归属和持仓快照，同步期间或快照变化时要求重试。持仓按市值降序，市值占比分母为持仓总市值。估值按可用人民币报价计算，单次最多查询 100 个标的，外币和缺报价持仓仍显示数量。报价不全时，账户总市值、总浮盈亏和集中度显示为不可用。持仓快照及账户标识由业务接口处理，工具结果直接返回终端。

### 智能量化追问与离线验证

启用 Python 规划器后，选股后可输入「查第 2 只的行情」，再问「再看第 3 只」或「再查 #1」。行情、持仓和策略草稿不会覆盖最近一次成功选股的序号。点击「返回选股结果」可重看原始榜单（不刷新行情）。新榜单替换旧榜单，新建对话、切换账户或断开连接会清空引用。序号由引擎按当前连接、会话及结果 ID 解析。已有核验过的六位证券代码时可问「刚才那只现在多少钱」。这些固定问法在规划器内直接解析，无需调用外部模型，行情数值仍来自行情服务。

模型单轮只允许一个已声明的工具调用。规划器检查必填项、参数类型、枚举、取值范围及重复字段，持仓工具不接受模型指定账户。业务参数和数据权限仍由引擎核验。

从 XEngine 仓库根目录执行 `python -B -m unittest discover -s python/ai -p test_agent.py -v` 可离线验证，无需模型密钥或交易账户。

### AI 策略预览与验收

以下仅用于测试草稿，不发送委托。除双均线沿用原有默认卖出规则外，卖出必须说明全部或股数。触发价和比例按十进制字符串传输，比例 5% 写为 5。服务端复用 CSettings 校验，客户端打开草稿时关闭启用和自启动。

| 类型 | 示例输入 |
|---|---|
| 双均线 | 给 600519 生成日线 5 和 20 日均线草稿，上穿买入 100 股，下穿全部卖出 |
| 止盈止损 | 给第 2 只生成止盈 10%、止损 5% 的策略草稿，触发时卖出全部 |
| 移动止盈 | 000001 移动止盈，达到 20 元启动，回撤 3% 时卖出 100 股 |
| 价格突破 | 000001 向上突破 12.50 元时买入 100 股，生成策略草稿 |

取消和超时会作废待处理请求并丢弃迟到回包。已在执行的模型 HTTP 请求可能继续占用工作线程直至结束，繁忙时稍后重试。模型服务只需接收用户问题、工具描述和上一只已核验代码。请勿在对话框中输入凭据、账号等敏感信息。

在安装 requirements.txt 的环境执行 `python -B python/ai/check_sdk.py`，脚本拒绝网络连接，以模拟流式分片验证 Qwen-Agent 和 OpenAI SDK。嵌入式测试需保持 XEngine 工程目录与 python 目录同级，指定 CPython 3.12 的开发头文件及共享库。以下命令从 XEngine 仓库根目录执行，依赖库路径按本机调整。

```sh
cmake -S XEngine -B build-ai -DXENGINE_ENABLE_PYTHON_AI=ON -DPython3_ROOT_DIR="$PYTHON_PREFIX" -DXENGINE_MODE=release
cmake --build build-ai --target XEngine ai_runtime_tests market_subscription_tests
ctest --test-dir build-ai -R '^(ai_runtime_tests|market_subscription_tests)$' --output-on-failure
```

真实模型验证应在隔离联调环境使用服务端密钥和模拟账户。核对以上四种预览及缺参数场景、持仓越权拒绝、超时恢复、行情来源和时间、选股追问。确认未创建或启动策略，未生成委托。离线 SDK 回放无法证明线上模型对自然语言的理解正确。
