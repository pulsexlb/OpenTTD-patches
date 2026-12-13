# PXP Debug Port v1

游戏内授权、监听、全公司采集和本地记录均由客户端完成。日常联机只需游戏程序。外部 MCP 适配器、命令行和详细分析工具使用 Python 3.9 或更高版本，无需第三方包。

## 地下车库识别

单车详情和车队扫描中的 `head_depot_level` 和 `tail_depot_level` 分别表示行进方向车头、车尾已进入的地下车库层级。零和负数都是有效层级。地面车库及尚未进入地下车库的端部返回 `null`。`depot` 表示车头处于车库内，`underground` 和 `tail_underground` 仅表示地下运行轨道。列车逐节进出库时，两端的状态可以不同。

## 联机调试授权

请让服务器与客户端使用同一测试版本。服务器启动后，在服务器本地控制台输入 `settings_debug <密码>`。尖括号表示需要替换的参数。密码限 1～128 字节，包含空格时用双引号包住。小写 `off` 用于关闭授权。服务器默认关闭调试授权，重启后需要重新设置，密码不写入配置和存档。

1. 直接双击本版 `openttd.exe` 并加入同版本服务器。普通启动不需要脚本或环境变量，未授权前不创建本机密钥、不监听、不采集。
2. 完成联机并进入地图后，在客户端游戏控制台输入 `debug_access <密码>`。需要加密的游戏连接。刚进大地图时，客户端可能仍在追赶服务器进度。此时服务器会拒绝本次授权并保留游戏连接，不核验密码或计入错误次数。追上后请重新输入命令。连续输错密码 5 次后，该连接冷却 30 秒。
3. 正确授权后控制台收起，自动弹出“PXP 调试控制”。客户端独占监听 `127.0.0.1:3980` 并开始全公司采集。面板显示列车数、累计触发次数和最近 5 秒内是否有经过认证的本机工具连接。手动工具和 AI 都会点亮连接提示。可输入 `debug_status` 查询授权。
4. 客户端输入 `debug_logout` 可以停止本机接口并退出授权，游戏连接保持。断线和撤权也会关闭客户端接口。返回单机后如需恢复采集，可用启动器重新启动。

服务器用 `debug_status` 查看状态，用 `debug_clients` 查看已授权客户端。用 `debug_kick <客户端ID>` 撤销单个连接的授权，玩家仍可继续游戏。同一连接在服务器重新设密之前不能再次授权。这里使用客户端 ID，请勿填入车号或车辆 ID。重新设置密码或输入 `settings_debug off` 会清空所有授权。

这一步只开放本机只读接口，列车数据来自客户端本地模拟。服务器仅回复授权与运行状态。服务器自身的本机接口和单机接口独立配置。调试权限不授予 RCON 或设置权限。本机接口与游戏服务器使用独立凭据。AI 软件可以按需连接本机只读接口，游戏不会自行联系外部模型。

只在本地控制台输入密码。游戏图形控制台对直接输入的两条密码命令做遮挡，跳过回显、历史和命令调试输出。外部终端仍可能记录输入。请勿把真实密码写进脚本、聊天、日志或截图。调试密码与下文的本机接口密钥相互独立。

开发回归脚本 `regression/debug_port/access.py` 使用隔离目录和临时随机凭据，需使用日期正常推进、列车运行且无外部 NewGRF 依赖的测试存档。

## 游戏内调试控制窗口

“服务器上次回报”显示授权时或最近一次刷新时收到的帧号与 Tick。“客户端实时数据”约每 250 毫秒在本机刷新一次。两行采样时刻不同，帧号相差较大时也不能直接判定失步。需要检查一致性时，请使用下方的多端同帧比对。

| 操作 | 效果 |
| --- | --- |
| 刷新服务器数据 | 向服务器请求一次最新帧号与 Tick。窗口关闭后收到的回复不会重新弹窗。 |
| 停止本机接口 | 断开本机采集工具并停止监听，保留游戏连接和调试授权。 |
| 启动本机接口 | 仍有授权时重新监听，原生采集使用新目录。 |
| 打开记录目录 | Windows 原生采集中打开当前目录。双击 `index.html` 查看事件，刷新可更新。 |
| 关闭窗口 | 保留授权和接口当前状态。输入 `debug_window` 可重新打开，无需再次输入密码。 |
| 退出调试授权 | 与 `debug_logout` 效果相同，关闭窗口和本机接口，继续游戏。 |

如果接口未启动，请检查 3980 是否已被其他客户端使用，确认用户数据目录可写且已有 `debug.key` 为 64 个十六进制字符。程序不会覆盖损坏的密钥。解决占用或目录问题后可点“启动本机接口”重试。如果显示记录失败，请检查磁盘和目录权限，再停止并重新启动接口。

**联机复核步骤**

在隔离服务器开设测试密码，客户端加入后先输入错误密码，确认没有弹窗。正确授权后确认仅打开一个面板。刷新一次，再关闭面板并用 `debug_window` 重开。停止接口后用 `status.cmd` 确认断开，再启动接口复查。分别测试退出授权、服务器撤权、服务器改密、关闭授权和断线，检查面板随授权结束关闭，且旧授权不能重开窗口。每项测试前重新授权，单人撤权后先重新连接。

## 自动采集和本地 AI 工具

直接启动的客户端仅在联机授权后采集。后台线程约每 500 毫秒请求一次不可变快照，按列车保留触发前 32 个和触发后 48 个样本。事件包含正常操作，累计触发数不能作为故障数量。每次开启创建独立的 `%LOCALAPPDATA%\PXP\captures\capture-auto-<会话标识>-native` 目录。窗口关闭后继续记录。

原生采集不占用四个本机连接名额。停止接口、退出授权或断线后，原生记录器结束当前记录并退出。重新启动接口或重新授权会新建记录目录。异常记录采用已有触发条件和前后样本窗口。自动模式持续监测当前授权会话，滚动保留最多 128 个已经结束采样的事件。其中单纯降速或停车后进入装卸的记录最多占 32 个位置。伴有 PBS 中断或地下预留认领丢失的事件不占这 32 个名额。超过容量时会替换较早的记录。断线、读档或超时可能同时截断大量采样。在已有 128 条完整记录的情况下，这些未完成窗口最多替换其中 32 条。尚有空位时可直接存入。既有会话和手动记录目录不受影响。已生成的报告保留在本机，可用 `open-captures.cmd` 打开。不会自动删除历史。

自动记录的事件编号按触发顺序递增，不会在同一记录目录内重复使用。`status.json` 的 `events` 是累计触发数，`retained` 是已保留的事件数，`pending` 是仍在采样的数量。每列车最多同时保留一个待完成窗口，最新 4 个窗口另存为 `preview.json` 供实时查询。其余未完成窗口暂存内存，强制终止程序可能丢失未完成的观测。文件名中的数字是可复用的位置，查询请使用 `history --id` 或 `pxp_incident` 和事件自身的 `id`，不要用文件名推算。已经轮换掉的事件会返回未找到。需要完整保留某辆车的记录时，另开手动模式按车辆筛选并及时归档。

### 连接支持 MCP 的 AI 软件

1. 如需 AI 查询，先安装 Python，再运行 `ai-status.cmd`。成功时 `game` 显示客户端运行状态，`capture.state` 为 `recording` 表示已开始记录。
2. Windows 包中的 `pxp-debug-mcp.json` 供支持 `mcpServers` 的本机工具导入。也可以按其中的 `command` 和 `args` 配置标准输入输出方式，工具名称为 `pxp-debug`。目录或 Python 安装路径变动后，在新目录运行 `python -B pxp_ai.py --config` 可查看新的配置。多实例可传 `--port` 和 `--key-file`。配置文件不含密码或密钥内容。
3. 首次配置完成后，AI 软件按需启动 `pxp_ai.py`。游戏启动器不会启动模型或自动修改 AI 软件配置。接口只查询本机客户端数据，没有网页、HTTP 监听、游戏写命令、任意文件读取或主动上传功能。调用工具的软件可以把返回的数据交给所选模型，请按需要决定是否连接外部服务。

| 只读工具 | 用途 |
| --- | --- |
| `pxp_status` | 当前授权客户端的帧号、Tick、暂停状态、采样时间和记录状态 |
| `pxp_train` | 用 `vehicle_id`，或 `company` 和 `unit` 查询单车制动和预留 |
| `pxp_fleet` | 按公司筛选，`offset` 从 0 开始，`limit` 最多 50。每次调用取新快照，跨页不能视为同帧 |
| `pxp_incidents` | 当前授权会话最新自动记录中的异常，最多 20 起，可按公司、车号和车辆 ID 筛选 |
| `pxp_incident` | 用 `id` 读取单次事件分析，`offset` 控制样本起点，每页最多 8 条 |

例如，向已配置工具的 AI 提问“查看 13 公司 142 号列车最近一次降速，列出最低速度、PBS 剩余距离和制动依据。证据不足时标明缺少哪些数据。”查询当前列车可传 `{"company":13,"unit":142}`。每次查询都会核对授权状态。撤权后接口拒绝继续查询。已返回给外部软件的内容和本地历史不会被追溯清除。

## 启动和检查

单机、服务器或多实例使用以下兼容方式。显式传入端口和密钥时，客户端保留外部采集器模式，避免重复写入。普通联机跳过本节。

```powershell
python -B utils/pxp_debug.py launch --auto build-win64/openttd.exe -x
python -B utils/pxp_debug.py status
python -B utils/pxp_debug.py watch --interval-ms 250 --count 10
```

启动器默认使用 3980，在当前用户的本机配置目录创建 32 字节随机密钥，Windows 默认位置为 %LOCALAPPDATA%\PXP\debug.key，其他系统为 ~/.config/PXP/debug.key。可在子命令前传入 --port 和 --key-file，连接命令须使用相同的参数。多实例请分配不同端口，建议使用不同的私有密钥文件。由管理员配置时，进程环境变量 PXP_DEBUG_PORT 为十进制端口 1～65535，PXP_DEBUG_KEY 为 64 位十六进制字符串。客户端优先使用环境中的密钥。不要把密钥写入版本库、日志或命令行参数。未设置以上变量时，客户端只在授权后开启 3980 和内置采集。

端口被占用、密钥无效时，游戏继续运行，调试接口不启动。单机和服务器的本机监听在主循环前启动，退出时停止。联机客户端受上述授权流程控制。接口不依赖 Admin Port，不执行控制台、写入、暂停、存档等命令。只在可信本机使用，链路未加密，禁止直接暴露到公网。历史由本机记录器保存。服务器不提供远程连接、历史回放或逐帧 PBS 事件。

## 异常自动捕获与历史

普通授权客户端及使用 launch-debug.cmd 的授权客户端已自动采集，无需重复开启。仅需手动记录时先运行 launch-manual.cmd（源码启动命令去掉 --auto），载入游戏并完成所需的联机授权后再运行 capture-all.cmd 监测全公司，或运行 capture-142.cmd 仅监测 13 公司 142 号。按 Ctrl+C 停止。运行 history.cmd 查看最近一次记录的摘要，open-captures.cmd 打开记录目录。记录器不需要启动第二个游戏客户端。

在测试包目录执行以下命令可调整范围、采样间隔和保留长度。每次 capture 使用一个新目录。history 在游戏关闭后仍可查看结果，--run 接受启动时显示的完整记录目录路径。源码目录中将 pxp_debug.py 换成 utils/pxp_debug.py。

```powershell
python -B pxp_debug.py capture --company 13 --interval-ms 250
python -B pxp_debug.py capture --vehicle-id 95196 --interval-ms 100 --before 64 --after 96
python -B pxp_debug.py history
python -B pxp_debug.py history --id 1
```

全公司和单公司采样使用 train.scan。全公司和单车均提供实际执行的制动距离检查、原生 PBS 前瞻与地下预留区间。指定车辆 ID 或公司与车号时使用 train.get，可额外看到首尾车辆编号和地下路径的地块明细。手动模式默认每 250 毫秒发起一次请求，前 32 个有效样本保存在内存，手动模式触发时立即写入文件，再追加 48 个有效样本。自动模式完成采样窗口后按上述保留规则写入。一个窗口内的多种触发合并保存。记录有 tick 和 frame，帧率、暂停、网络和扫描耗时都会影响样本间隔。

| 触发标记 | 规则 |
| --- | --- |
| speed_drop | 与前窗峰值相比同时下降至少 20% 和 20 个内部速度单位。可用 --drop-percent 和 --min-drop 调整。 |
| unexpected_stop | 速度由正值降到零，可包含等信号或正常待避。 |
| pbs_gap | 上次仍在行驶，非车库预留剩余至少 32，本次前瞻消失或非车库余量降至非正。 |
| underground_claim_lost | 地下认领从有变无，当前运行前端仍在地下。 |

装卸、车库、停止标志、事故及目的地变化会重置比较基准。后窗发现装卸时标记 station_stop。只有降速且同一时刻弯道上限低于峰值、与车速相差不超过 2 时标记 curve_limit。其他记录可能标记 suspected。标签仅供筛选，进路自然结束、后续装卸或正常限速都可能和异常重叠。应按 samples 对照原始数据。trigger_tick 是首次达到阈值的时刻，首次减速可能更早。

Windows 默认写入 %LOCALAPPDATA%\PXP\captures，使用 --output 可指定父目录。settings.json 记录参数，status.json 记录最近采样和结束原因，event-0001.json 等文件包含前后样本。手动模式每次默认最多记录 128 件，之后收完已触发事件便停止，旧目录不会自动删除。--max-events 范围为 1～512，--before 为 1～128，--after 为 0～128，--interval-ms 为 50～60000。--count 限定请求轮数。快照回退、列车消失、采样超时或断开会截断窗口并标明原因。程序被强制结束时最后一份文件可能仍标为 recording。跨存档请重新启动记录器，同一进程内读入更晚时刻的存档未必能自动识别。记录中含有公司、车辆和地图信息，请妥善保管。

## 离线分析

原生模式自动维护 `index.html`，包含记录编号、公司、车号、触发帧、速度和分类，点击编号读取对应的样本。使用 Python 记录器时，记录器在每个事件结束时输出判断代码。一次录制结束且有事件时，在该轮目录生成 analysis.html 和 analysis.json。双击测试包中的 analyze.cmd 可重新分析最近一轮并打开中文报告，无需启动游戏或提供密钥。历史目录的事件原文保留不变。若录制进程被强制结束，可以重新分析最后已写入的样本。

```powershell
python -B pxp_debug.py analyze --open
python -B pxp_debug.py analyze --run "D:\captures\capture-example" --company 13 --unit 142 --open
python -B pxp_debug.py analyze --vehicle-id 95196 --from-frame 226867 --to-frame 227456
```

--run 使用实际录制目录，--output 指向存放多轮录制的父目录。--id 按事件编号选择。条件可组合，帧范围按触发帧筛选，保留完整前后窗口。单机没有联机帧号，按模拟时刻展示，不能通过帧范围匹配。筛选结果写到 filtered.html 与 filtered.json。单个事件损坏时单列错误，其余继续分析。

同一模拟时刻的硬上限或建议上限低于降速前峰值且与速度相差不超过 2 时标为吻合。制动余量等于剩余距离减去所需距离和安全边距，只有正值才满足。窗口最低余量可能出现在速度恢复之后，需对照发生时刻。若最低速度附近 PBS 剩余距离从 0～32 增加至少 16，随后采样提速，只记录时间关联。地下认领在尾部出洞后释放，不作为车头仍在地下时的认领中断。没有采到的检查和旧版缺失字段显示为未采到，不能据此认定故障。曲线横轴为模拟时刻，单独展示硬上限，建议上限的匹配情况见证据表。

## 多端同步比对

用于在同一局联机游戏中核对服务器和一至三个客户端的可见列车状态。各进程仍只监听本机回环地址。采样不要求先发生降速，也不要求各端同时报警。请选择同一游戏版本、同一存档和相同的列车筛选条件。每次对照只覆盖共同采到的字段与帧，不能代替原生同步校验。

### 同一台电脑

在独立测试包中，确认服务器和两个客户端已经进入同一局并开始运行。若三个进程已用同一本地密钥启用 3980、3981、3982 三个调试端口，服务器使用 3980，双击 sync-local.cmd 即可。脚本只连接已有进程。仅有一个客户端或使用其他端口时在测试包目录运行下列命令，第一行扫描所有公司，第二行仅采集 13 公司 142 号。

```powershell
python -B pxp_debug.py --port 3980 sync --peers 3981 --count 20 --open
python -B pxp_debug.py --port 3980 sync --peers 3981 3982 --company 13 --unit 142 --open
```

### 不同电脑或不同密钥

各端分别使用自己的密钥和本机端口，在同一局中尽量同时开始。双击 sync-record.cmd 使用默认端口和全部列车。也可以用以下命令，--match 为本轮共用的非敏感标签，不能证明两端确实处于同一局。标签不一致时拒绝比对。可按 --company、--company 和 --unit 或 --vehicle-id 选择范围。

```powershell
python -B pxp_debug.py --port 3980 sync --match test-01 --vehicle-id 95196 --count 60
```

open-sync.cmd 打开 %LOCALAPPDATA%\PXP\sync。每轮单独建目录，端点子目录名为 port-端口号，内含 trace.json 和压缩的帧文件。只需收集这些子目录并按端点分开放置，避免同名覆盖。记录含地图与车次信息，不含密钥。比对无需连接游戏，也不要交换 debug.key。以下示例假设已把各端的 port 子目录分别命名为 server、client-a 和 client-b。

```powershell
.\compare.cmd --server D:\captures\server --client D:\captures\client-a D:\captures\client-b
```

也可将服务端和客户端各自的旧版 capture 事件目录直接传给 compare。非联机记录、同端重复输入、不同采集范围、混合会话、相互矛盾的重复记录会被拒绝。旧事件未触发或没有重叠时无法证明各端一致。旧事件目录只和旧事件目录比较。

### 阅读报告

comparison.html 为中文报告，comparison.json 保留按客户端汇总的字段计数、两端独有帧、时刻冲突及最早 50 项字段差异。多端自动比对的报告在本轮目录，离线比对会新建 comparison 子目录。--output 可指定输出父目录。报告按联机帧、模拟时刻、车辆 ID 对齐，按帧、车辆 ID 和字段名排序。同一帧中多字段的先后顺序没有因果含义。制动限速和余量只在两端都记录了该时刻的实际计算时比较。未采到的字段、只有一端存在的车辆与同帧时刻冲突单列。PBS 或地下预留对象从有到无属于状态差异。

运行中每到 10 的整数倍联机帧才可取样，默认请求 30 次，--count 可选 1～300。暂停、追帧和大图传输可能漏采。每次等待最多 3 秒，累计 3 次超时停止。每端每轮压缩数据最多 32 MiB，单帧解压后最多 32 MiB。断线保留已完成的帧。只有明确收到非空、同帧同时刻的共同车辆样本时才能判断可比字段是否一致。原生校验和及随机种子需要另查游戏同步记录。

## 查询列车

Windows 测试包中直接启动游戏，加入服务器并授权后另开终端执行下列命令。用 watch-142.cmd 可直接跟踪 13 公司 142 号车。公司号采用游戏界面的编号，从 1 开始。跨存档时应重新核对车辆 ID。

```powershell
.\trains.cmd --company 13
.\train.cmd --vehicle-id 95196
.\watch-train.cmd --company 13 --unit 142 --interval-ms 100 --count 10
```

在源码目录中分别使用 python -B utils/pxp_debug.py trains、train 或 watch-train 和相同参数。省略 trains 的公司参数会列出所有公司的主列车，客户端自动合并分页。单车查询必须且只能指定 vehicle_id 或同时指定 company 和 unit。找不到或匹配多辆车时 train 为 null，reason 分别为 train_not_found 或 ambiguous_train。

### 如何判断洞口降速

先对照 speed、destination、loading 和 stopped，再对照下表。x、y 为运行前端所在的格坐标，x_pos、y_pos 为原始位置，每格 16 个单位。z 和速度使用游戏内部值。head_id、tail_id 按实际行驶方向排列，vehicle_id 是逻辑主车 ID。

| 字段 | 含义 |
| --- | --- |
| braking | 本次采样期间最近一次实际限速计算，包含计算时刻 tick、计算前速度 speed_before、硬上限 strict 和建议上限 advisory。对应的 source 表示收紧上限的来源，不能单凭它断定降速根因。 |
| braking_check | 实际预留余量检查。remaining 大于 required 加 margin 时 enough 为真。 |
| pbs | 原生前瞻中的预留终点 end_tile、剩余距离 remaining、前瞻边界 horizon、下一次延伸位置 extend_in 和前方信号距离 signal_in。相对距离使用内部单位，负值表示已越过对应位置。 |
| underground、tail_underground | 前端和尾端是否分别处于地下轨道。 |
| claim、reservation | 地下预留是否存在及其所有者、路径长度和区间 [first, end)。start、last、next_unreserved 分别描述首段、末段和下一未预留段，joined_exit 表示衔接出口。地块号使用地图索引。 |

联机运行时，采样最多等待 250 毫秒以便模拟推进，暂停时直接返回。没有执行相应计算或没有相应对象时字段为 null，不能当作零或故障。实时抽样可能错过短时变化。诊断时按同一 session、tick 和车号整理记录，同时保留进洞前后的样本。列车清单仅含摘要，详细字段需用单车查询或订阅。

## 协议

TCP 每帧由 4 字节大端无符号长度和 UTF-8 JSON 消息组成。请求正文为 1～4096 字节的对象，固定字段为 v、id、method 和 params。v 固定为 1，id 是 0～2147483647 的整数。params 仅接受下表所列参数，不支持数组和更深层嵌套。每个响应包含 v、session、id 和 result 或 error。事件包含 v、session 和 event。每个进程有独立的随机 session，每个连接有独立的 nonce。两者均为 64 位小写十六进制字符串。

| 方法 | params | 结果 |
| --- | --- | --- |
| auth | proof | read_only 和 topics |
| ping | 空对象 | pong |
| status | 空对象 | 最新快照、游戏进程编号 pid 和联机只读授权标记 authorized |
| train.list | 空对象或 company，续页传 snapshot 和 cursor | 每页至多 16 辆，同一连接用上页的 snapshot 和 next 续读，next 为 null 时结束。新清单替换旧清单。 |
| train.sync | 空对象、company 或单车选择参数 | 等待下一次已推进的十帧节点。单车返回 train.get 格式，其余返回 train.scan 连续响应。单机返回 network_game_required。 |
| train.scan | 空对象或 company | 同一 id 连续返回同一快照的多帧 result，每帧至多 4 行，next 为 null 时结束。期间无需发送续页请求。 |
| train.get | vehicle_id 或 company 和 unit | 采样时刻和 train |
| subscribe | topic 为 train.state 时带单车选择参数，game.tick 无选择参数，interval_ms 为 50～60000 的整数 | 已接受的订阅参数，重复调用替换当前设置 |
| unsubscribe | 空对象 | true，取消当前订阅 |

服务端先发送 hello 和 nonce。客户端在 5 秒内发送 auth。proof 按以下表达式计算，key 为原始 32 字节密钥。认证失败、非法帧或版本错误会关闭连接。已认证连接收到不支持的方法或参数时返回 unsupported_method_or_params。

```python
hashlib.blake2b(f"PXP-Debug/1\n{session}\n{nonce}".encode("ascii"), key=key, digest_size=32).hexdigest()
```

状态快照和 game.tick 事件的 data 含 role（offline、server、client）、mode（menu、game、editor）、paused、tick（模拟时刻）、frame（联机帧，单机为 null）和 age_ms（快照年龄）。首次发布前 role 与 mode 为 starting。载入期间可能读到旧快照。订阅按墙钟时间抽样，事件 seq 在连接内递增。暂停时 tick 可重复，加速时可跳过时刻，换档时可回退。此流不提供完整逐帧记录或跨端同步证明。

最多 4 个连接，读写和认证全部在独立线程。状态发布遇锁忙时跳过。收到列车请求后，游戏线程按需复制全图列车状态，工作线程读取不可变快照。大图上的高频订阅有额外开销。若 3 秒内未得到新快照，查询或订阅事件返回 error 为 sample_timeout，订阅仍继续。读档或联机加入期间遇此情况可在地图就绪后重试。每端仅保留一个待发包，发送阻塞 5 秒断开，未订阅空闲 120 秒断开。接收端按请求 id 配对，处理请求时可能插入订阅事件。重连后重新认证并订阅。

## 回归

使用同一构建生成的、可自动推进且无需额外 NewGRF 的小型测试存档副本。脚本在指定工作目录下生成独立配置和日志，只连接自己的回环测试进程。发布前还应运行自动待避实车回归，并交叉验证开启和关闭端口的联机同步记录。

```powershell
python -B -m unittest discover -s regression/debug_port -p "test_*.py"
python -B regression/debug_port/smoke.py build-win64/openttd.exe path/to/fixture.sav --work build-win64
```
