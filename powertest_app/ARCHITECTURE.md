# PowerTest 上位机架构与启动流程

## 1. 两种启动方式

在 `powertest_app` 目录下，可以使用：

```powershell
D:\conda_base\envs\powertest\python.exe run_app.py
```

或者：

```powershell
D:\conda_base\envs\powertest\python.exe -m powertest
```

两者最终都调用 `powertest.app.main()`，只是入口形式不同。

- `run_app.py`：适合源码开发直接运行，入口文件直观。
- `python -m powertest`：Python 执行包内的 `__main__.py`，适合后续打包和模块化发布。

## 2. 启动顺序

```text
run_app.py / powertest.__main__
              │
              ▼
       powertest.app.main()
              │
              ├─ 初始化 logging
              │
              ├─ 创建 QApplication
              │    └─ Qt 窗口系统、主线程事件分发和全局应用状态
              │
              ├─ 设置 Fusion 风格和全局样式
              │
              ├─ 创建 AppController
              │    ├─ ConfigStore.load() 读取 Broker 与订阅配置
              │    ├─ 创建 DeviceStore
              │    ├─ 创建 MqttService（此时尚未连接 Broker）
              │    └─ 连接 MQTT 信号到控制器槽函数
              │
              ├─ 创建 MainWindow(controller)
              │    ├─ 创建工具栏、DevicePanel 和 PowerChart
              │    ├─ 连接按钮、设备选择与控制器信号
              │    └─ 创建 150ms 单次消息合并定时器（无独立周期曲线刷新）
              │
              ├─ window.show()
              │
              └─ app.exec()
                   └─ 进入 Qt 主事件循环，程序在此持续运行
```

`app.exec()` 不是循环调用一次就结束，而是持续处理：

- 鼠标和键盘事件；
- QTimer 定时刷新；
- MQTT 网络线程发来的 Qt 信号；
- 窗口重绘、缩放和关闭事件。

主窗口关闭后，`closeEvent()` 先停止 QTimer 和 paho 网络线程，Qt 再退出事件循环，`main()` 返回退出码。

## 3. Broker 连接流程

```text
用户点击“连接 Broker”
        │
        ▼
MainWindow 打开 BrokerDialog
        │
        ▼
用户确认参数，生成 BrokerConfig
        │
        ▼
AppController.connect_broker()
        ├─ 保存配置
        ├─ 通知界面“正在连接”
        └─ MqttService.connect_broker()
             ├─ 创建 paho Client
             ├─ 设置认证和回调
             ├─ connect_async()
             └─ loop_start() 启动 paho 网络线程
```

`connect_async()` 不会等待连接完成。Broker 返回 CONNACK 后，paho 网络线程调用 `_on_connect()`，恢复全部订阅并发送 `connected` Qt 信号，界面随后显示已连接。

## 4. 功率消息到曲线的完整流程

```text
ESP32 发布 power/v1/{device_id}/telemetry
                    │
                    ▼
                  EMQX
                    │ QoS 0 投递给上位机
                    ▼
       paho 网络线程 _on_message()
                    │ 只解码 UTF-8 并 emit message_received
                    ▼ Qt 排队信号，切换到主线程
       AppController._on_message()
                    │
                    ├─ protocol.route_message()
                    │    ├─ 校验 Topic 和 JSON
                    │    └─ 构造 PowerSample
                    │
                    ├─ DeviceStore.apply_sample()
                    │    ├─ 首次出现则分配颜色索引
                    │    ├─ 更新最新功率和在线状态
                    │    └─ 向有界 deque 追加曲线点
                    │
                    └─ emit devices_changed()
                         │
                         ▼
              MainWindow 只设置 _dirty=True
                         │
                         ▼ 数据同步 QTimer 到达刷新周期
              DevicePanel.refresh() + PowerChart.refresh()

PowerChart 在 MQTT 消息到达后按每台设备的 sample_revision 追加新增采样，
缩放事件处理和数据刷新相互独立。运行时保持用户缩放后的 xSpan，并将 X 视窗
右端移动到最新数据；保持的是跨度而不是旧 xMin/xMax。Y 用户缩放范围不被重置。
需要自由查看历史时可先暂停。ViewBox 默认同时支持 X/Y 滚轮缩放和拖拽平移，
初始 X 显示全部数据；用户缩放后保持 xSpan 跟随最新数据。刻度由 pyqtgraph 按
刻度按当前 xMin/xMax/yMin/yMax 动态计算。表格通过 150ms 单次定时器合并更新。
鼠标提示按屏幕像素距离吸附真实数据点，空白区域不显示信息。设备颜色可由
用户自定义，并同时应用到表格色块和已有曲线。
```

设备列表和曲线都读取同一个 `DeviceStore`，因此当前值、设备颜色、显隐状态和曲线不会出现多套数据源。

## 5. 状态消息流程

`power/v1/{device_id}/status` 经过相同的线程边界，但由 `parse_status()` 转成 `DeviceStatus`。`DeviceStore` 只修改在线状态，不清空历史曲线。

上线消息由设备正常发布；异常离线消息由 EMQX 根据设备 LWT 发布。上位机只负责订阅和显示，不需要区分消息是设备主动发出还是 Broker 代发。

## 6. 线程与对象归属

### Qt 主线程

负责：

- 所有 QWidget、对话框和曲线操作；
- AppController 的消息分发；
- DeviceStore 读写；
- QTimer 刷新。

### paho 网络线程

只负责：

- TCP/MQTT 连接和自动重连；
- 接收 MQTT 消息；
- 通过 Qt 信号发送连接状态和原始报文。

网络线程不能直接调用 `DevicePanel.refresh()`、`PowerChart.refresh()`，也不能直接修改 `DeviceStore`。这种边界避免了 Qt 跨线程控件访问和设备数据竞争。

## 7. 目录和文件职责

```text
powertest_app/
├── requirements.txt          # Python 第三方依赖
├── README.md                 # 安装、启动和功能说明
├── ARCHITECTURE.md           # 本文档：启动、线程和消息链路
├── run_app.py                # 源码启动脚本，只调用 main()
├── powertest/
│   ├── __init__.py           # 包说明和版本号
│   ├── __main__.py           # 支持 python -m powertest
│   ├── app.py                # QApplication 装配和 Qt 事件循环
│   ├── models.py             # BrokerConfig、PowerSample、DeviceState 等纯数据模型
│   ├── protocol.py           # Topic/JSON 校验与协议对象转换
│   ├── device_store.py       # 设备状态、颜色索引、可见性和有界历史
│   ├── config_store.py       # 默认订阅、主题校验、JSON 配置加载与原子保存
│   ├── mqtt_service.py       # paho 生命周期、订阅、重连和 Qt 信号适配
│   ├── controller.py         # 应用协调层，不含控件代码
│   ├── theme.py              # 全局 QSS 和曲线颜色
│   └── ui/
│       ├── __init__.py
│       ├── main_window.py     # 主窗口装配、按钮事件、QTimer 统一刷新
│       ├── device_management_dialog.py # status 设备注册表、在线优先、刷新与添加
│       ├── history_dialog.py  # 历史 DB/设备/时间段选择，后台只读导入
│       ├── broker_dialog.py   # Broker 参数输入，不执行连接
│       ├── subscription_dialog.py # 主题列表编辑，不直接调用 MQTT
│       ├── device_panel.py    # 设备/图例表格、在线状态、显隐和选中
│       └── power_chart.py     # pyqtgraph 曲线、高亮、自由缩放和悬停读数
└── tests/
    ├── test_protocol.py       # 功率/状态协议、异常输入和时间转换
    ├── test_device_store.py   # 设备创建、状态更新和颜色索引
    └── test_config_store.py   # 订阅通配符校验和配置读写
```

## 8. 设备发现与误删恢复

DeviceStore 将“status 发现的实时设备注册表”和“已加入监控的设备”分开。
设备管理窗口读取 discovered_devices，在线设备始终排在离线/未知设备之前，
支持手动刷新和勾选添加。删除实时设备只清除 added/曲线内存，不移除注册信息；
后续功率样本仍更新最新值并可落库，用户可在设备管理中重新添加。

## 9. 历史数据导入

`HistoryImportDialog` 默认使用当前 `default_db_path()`，也允许用户选择其他 DB。
`HistoryDatabaseReader` 使用 SQLite `mode=ro` 和 `query_only`，按设备、别名及
时间段只读查询；实际样本读取在 QThread 后台执行。

导入结果由 `AppController.import_history()` 写入 DeviceStore，但不调用实时
记录器，避免重复写库。历史设备内部 ID 为 `history::原始ID`，显示名为
`历史｜原始ID-别名`，因此同名实时设备和历史设备可同时存在、分别配色和删除。

## 10. 后续扩展建议

- 增加数据库：新建独立存储模块，在控制器更新 DeviceStore 后追加持久化，不把 SQL 写进 UI。
- 增加报警：新建报警规则模块，根据 PowerSample 产生报警对象，再由界面显示。
- 增加 TLS：扩展 BrokerConfig、BrokerDialog 和 MqttService，协议和设备仓库无需修改。
- 增加导出：从 DeviceStore 或数据库读取，不直接抓取 pyqtgraph 图元。
- 更换 MQTT 库：保持 MqttService 信号接口不变，控制器和 UI 可以保持不变。
