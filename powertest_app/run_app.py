"""源码开发启动入口。

执行 ``python run_app.py`` 时，Python 会把本文件所在目录加入模块搜索路径，
因此可以导入同目录下的 powertest 包。真正的应用初始化放在 powertest.app.main，
本文件只负责启动，不放业务代码，避免入口层与业务层耦合。
"""
"""
powertest文件夹有 __init__.py 文件，Python 会把它识别为包。包内的模块可以相互导入，
导入app.py时，Python会在powertest文件夹下查找app.py文件，并执行其中的代码。由于run_app.py和powertest包在同一目录下，
因此可以直接导入powertest.app模块。
然后从里面调用main()函数，启动整个应用程序。main()函数会创建QApplication对象，加载配置，建立MQTT服务和设备仓库，并显示主窗口。
"""
from powertest.app import main


if __name__ == "__main__": # 避免当作模块导入时候被直接启动
    # main() 的返回值是 Qt 事件循环退出码，再交给操作系统。
    # 使用此判断可避免导入 run_app 模块时意外启动 GUI。
    # 调用 main() 函数，启动 QApplication、创建 AppController 和 MainWindow、显示窗口并进入 app.exec() 事件循环。
    raise SystemExit(main())
