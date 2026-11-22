| Supported Targets | ESP32 | ESP32-C2 | ESP32-C3 | ESP32-C5 | ESP32-C6 | ESP32-C61 | ESP32-H2 | ESP32-P4 | ESP32-S2 | ESP32-S3 | Linux |
| ----------------- | ----- | -------- | -------- | -------- | -------- | --------- | -------- | -------- | -------- | -------- | ----- |

# Hello World Example

Starts a FreeRTOS task to print "Hello World".

(See the README.md file in the upper level 'examples' directory for more information about examples.)

## 串口日志与 USB 接口

本项目的 `ESP_LOGI`、`ESP_LOGW`、`ESP_LOGE` 等 ESP-IDF 日志宏，以及 `printf()` 输出，都会通过 ESP-IDF 控制台输出。当前 `sdkconfig` 配置主控制台为 **UART0，115200 baud**，并启用了 **USB Serial/JTAG 辅助控制台**（见 `CONFIG_ESP_CONSOLE_UART_NUM=0`、`CONFIG_ESP_CONSOLE_UART_BAUDRATE=115200` 和 `CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y`）。应用日志代码目前主要使用 `ESP_LOGx` 宏；`snprintf()` 仅用于格式化缓冲区，不会自行输出到串口。

本项目目录中的 `原理图.pdf` 显示开发板有两个 USB-C 接口：

- **USB1** 接到 CH343P USB 转串口芯片，再连接 ESP32-S3 的 UART0。电脑上通常会出现一个 COM 端口。这是传统串口日志/下载接口。
- **USB2** 连接 ESP32-S3 原生 USB D+/D−，可用于 USB OTG/USB Serial-JTAG 等原生 USB 功能；它不是 CH343P 转出来的 UART COM 口。

通常用接在 **USB1** 的 COM 端口查看 UART0 日志：

```powershell
idf.py -p COMx monitor
```

将 `COMx` 换成设备管理器中实际显示的端口，例如 `COM5`。如需同时烧录并打开监视器，可运行：

```powershell
idf.py -p COMx flash monitor
```

退出监视器按 `Ctrl+]`。如果用 USB2，则需要主机识别 ESP32-S3 原生 USB Serial/JTAG 设备，并选择它枚举出的端口；实际端口名会因 Windows 驱动和连接方式而异。若 USB2 上没有日志，先使用 USB1 的 CH343P/UART0 接口核对输出，再检查 `menuconfig` 的 `Component config → ESP System Settings → Channel for console output` 配置。

注意：日志输出控制台与下载接口可以是不同路径。`idf.py monitor` 必须指定电脑上对应的端口；`ESP_LOGI` 本身不固定绑定某一个 USB 插座，它跟随当前 ESP-IDF 控制台配置。

## How to use example

Follow detailed instructions provided specifically for this example.

Select the instructions depending on Espressif chip installed on your development board:

- [ESP32 Getting Started Guide](https://docs.espressif.com/projects/esp-idf/en/stable/get-started/index.html)
- [ESP32-S2 Getting Started Guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s2/get-started/index.html)


## Example folder contents

The project **hello_world** contains one source file in C language [hello_world_main.c](main/hello_world_main.c). The file is located in folder [main](main).

ESP-IDF projects are built using CMake. The project build configuration is contained in `CMakeLists.txt` files that provide set of directives and instructions describing the project's source files and targets (executable, library, or both).

Below is short explanation of remaining files in the project folder.

```
├── CMakeLists.txt
├── pytest_hello_world.py      Python script used for automated testing
├── main
│   ├── CMakeLists.txt
│   └── hello_world_main.c
└── README.md                  This is the file you are currently reading
```

For more information on structure and contents of ESP-IDF projects, please refer to Section [Build System](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/build-system.html) of the ESP-IDF Programming Guide.

## Troubleshooting

* Program upload failure

    * Hardware connection is not correct: run `idf.py -p PORT monitor`, and reboot your board to see if there are any output logs.
    * The baud rate for downloading is too high: lower your baud rate in the `menuconfig` menu, and try again.

## Technical support and feedback

Please use the following feedback channels:

* For technical queries, go to the [esp32.com](https://esp32.com/) forum
* For a feature request or bug report, create a [GitHub issue](https://github.com/espressif/esp-idf/issues)

We will get back to you as soon as possible.
