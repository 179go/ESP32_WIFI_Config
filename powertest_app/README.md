# PowerTest 多板卡功率监控上位机

第一版桌面监控程序，使用 PySide6、paho-mqtt 和 pyqtgraph。

## 功能

- Broker 地址、端口、账号、Client ID 和 Keep Alive 配置。
- 默认订阅 `power/v1/+/status` 和 `power/v1/+/telemetry`，订阅 QoS 为 0。
- 新增、删除、恢复默认订阅，连接断开后自动重连并恢复订阅。
- 按 `device_id` 显示设备在线/离线、当前功率、上下限状态和采样时间。
- 多设备曲线使用固定颜色顺序，支持用户自定义颜色；所有曲线统一为实线。
- 简化横向网格，MQTT 新样本到达即追加，曲线无采样版本变化的设备不重复写数据。
- 默认 X/Y 均支持滚轮缩放和拖拽平移，初始显示全部数据，刻度随当前视窗动态计算。
- 运行时保持用户缩放后的 X 跨度并始终跟随最新数据；暂停后可自由查看历史。
- 新数据不会重置用户 Y 缩放范围，也不重建用户视窗。
- 未连接 Broker、暂停或没有在线可见设备时，不自动推进视口。
- 支持选择只读历史 DB、设备和时间段并后台导入；保留数据库中的设备重命名。
- 历史设备使用独立内部 ID，与同名实时设备分别显示，图例带“历史”标识。
- 设备管理窗口持续显示 status 发现的设备，在线优先排序，支持刷新、勾选或 Ctrl/Shift 行多选后批量添加，以及误删后重新添加。
- 删除实时设备只移出监控，仍继续接收、更新在线状态并落库；历史设备可单独删除。
- 设备列表即图例和当前值表格，支持滚动、多选批量删除、隐藏、全部显示和重复点击取消高亮。
- 实时与历史设备均可通过右键菜单一次选择并删除多台。
- 切换按钮按动作着色：连接/开始/显示为绿色，断开/停止/隐藏为红色。
- 右侧提供“导入历史数据”和“导出历史数据”（Excel 或 SQLite 归档）。
- 每台设备支持通过“修改颜色”按钮或双击色块自定义曲线颜色。
- “开始/停止”控制曲线显示；暂停时后台继续采集，恢复时同步最新数据。
- X 轴缩放只改变时间跨度，刷新时右端跟随最新数据；Y 轴按可见数据双向缩放。
- MQTT 消息驱动表格和曲线更新，150ms 合并多设备消息；没有独立的周期曲线刷新。
- 鼠标仅吸附真实数据点并显示设备、时间和功率，空白区域不显示提示。
- 配置保存在本机，采样历史仅保存在内存且每设备最多 7200 点。

## 启动

在本目录执行：

```powershell
D:\conda_base\envs\powertest\python.exe run_app.py
```

也可以：

```powershell
D:\conda_base\envs\powertest\python.exe -m powertest
```

首次点击“连接 Broker”，输入 EMQX 地址和账号。当前版本使用普通 MQTT TCP 连接，尚未提供 TLS 配置界面。

Windows 配置默认保存到：

```text
%LOCALAPPDATA%\PowerTest\config.json
```

## 模块边界

完整的启动流程、线程边界、MQTT 消息链路和文件职责见 [ARCHITECTURE.md](ARCHITECTURE.md)。

```text
powertest/
├── models.py           # 纯数据模型
├── protocol.py         # Topic 和 JSON 解析
├── device_store.py     # 设备状态与有界历史，不依赖 Qt
├── config_store.py     # 配置校验和持久化
├── mqtt_service.py     # paho 网络线程与 Qt 信号适配
├── controller.py       # 应用协调，不操作控件
├── theme.py            # 颜色和界面样式
└── ui/
    ├── broker_dialog.py
    ├── subscription_dialog.py
    ├── device_panel.py
    ├── power_chart.py
    └── main_window.py
```

MQTT 回调运行在网络线程，只发送 Qt 信号；设备状态、UI 和曲线更新都在 Qt 主线程执行。UI 不直接调用 paho，也不直接解析 Broker 数据。

## 30 设备 MQTT 模拟器

模拟器位于 [tools/mqtt_simulator.py](tools/mqtt_simulator.py)，默认创建 30 个独立 MQTT 连接，每台设备每秒发送一次功率。

在 `powertest_app` 目录运行：

```powershell
$env:MQTT_PASSWORD="你的EMQX密码"
D:\conda_base\envs\powertest\python.exe tools\mqtt_simulator.py
```

默认 Broker 为 `10.16.7.14:1884`，用户名为 `LCH`。也可以通过 `--host`、`--port`、`--username`、`--password` 参数覆盖。

- 设备 ID：`PWR-SIM0001` ～ `PWR-SIM0030`。
- 遥测：`power/v1/{device_id}/telemetry`，QoS 1，非 retained。
- 状态：`power/v1/{device_id}/status`，QoS 1，retained。
- 每台设备拥有独立 MQTT 连接和独立上报线程，在默认 5 秒窗口内随机上线。
- 首包时间随机，后续周期默认 1 秒并带 ±0.20 秒抖动，不会所有设备同时发送。
- 每次连接成功后发送上线消息。
- 终端输入 `kill 1` ～ `kill 30`（兼容 `keil 1`）可让指定设备发布下线消息并停止。
- Ctrl+C、输入 `quit` 或达到 `--duration` 指定时间后，发送离线消息并关闭全部连接。
- 使用 `--count`、`--interval`、`--jitter`、`--startup-spread`、`--lower`、`--upper` 调整模拟行为。

## 测试

```powershell
D:\conda_base\envs\powertest\python.exe -m unittest discover -s tests -v
```

测试覆盖协议解析、设备状态、订阅校验和配置持久化。
