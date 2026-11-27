"""支持 ``python -m powertest`` 的包启动入口。

Python 执行包中的 __main__.py 后，复用与 run_app.py 相同的 main()。
与直接执行脚本相比，这种入口更明确地区分“应用程序包”和“启动脚本”。
"""

from .app import main

# Qt 事件循环退出后，将其退出码返回给操作系统。
raise SystemExit(main())
