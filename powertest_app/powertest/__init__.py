"""PowerTest 桌面应用包。

包内分层约定：
- models/protocol/device_store：可独立测试的领域逻辑，不依赖 Qt 控件；
- mqtt_service/controller：网络接入和应用协调；
- ui：只负责显示和收集用户操作；
- app：创建 QApplication、控制器和主窗口，启动 Qt 事件循环。
"""

__version__ = "0.1.0"
