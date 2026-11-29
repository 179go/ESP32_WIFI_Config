| Supported Targets | ESP32 | ESP32-C2 | ESP32-C3 | ESP32-C5 | ESP32-C6 | ESP32-C61 | ESP32-H2 | ESP32-P4 | ESP32-S2 | ESP32-S3 | Linux |
| ----------------- | ----- | -------- | -------- | -------- | -------- | --------- | -------- | -------- | -------- | -------- | ----- |

# Hello World Example

Starts a FreeRTOS task to print "Hello World".

(See the README.md file in the upper level 'examples' directory for more information about examples.)

## 芯片与 Flash 配置

当前目标芯片为 **ESP32-WROOM-32E-N4**（经典 ESP32，4 MB Quad SPI Flash，无 PSRAM）：

- `sdkconfig.defaults` 选择 4 MB Flash，目标由 `idf.py set-target esp32` 生成。
- `partitions.csv` 为单 `factory` 布局，不再包含 OTA 分区：nvs 0x9000、phy_init 0xF000、factory 0x10000（2 MB）、storage 0x210000（约 1.94 MB SPIFFS），合计 4 MB。
- 没有 OTA 分区后，固件更新只能通过串口重新烧录。

## 串口日志与 USB 接口

本项目的 `ESP_LOGI`、`ESP_LOGW`、`ESP_LOGE` 等 ESP-IDF 日志宏，以及 `printf()` 输出，都会通过 ESP-IDF 控制台输出。当前控制台为 **UART0，115200 baud**（`CONFIG_ESP_CONSOLE_UART_NUM=0`、`CONFIG_ESP_CONSOLE_UART_BAUDRATE=115200`）。经典 ESP32 没有 USB Serial/JTAG，因此日志/下载只能走 UART0。

本项目目录中的 `原理图.pdf` 显示开发板有两个 USB-C 接口：

- **USB1** 接到 CH343P USB 转串口芯片，再连接 ESP32 的 UART0。电脑上通常会出现一个 COM 端口。这是当前唯一可用的串口日志/下载接口。
- **USB2** 原本连接 ESP32-S3 原生 USB D+/D−；换成经典 ESP32 后芯片没有原生 USB，该接口不能用于 USB Serial/JTAG、下载或日志。

通常用接在 **USB1** 的 COM 端口查看 UART0 日志：

```powershell
idf.py -p COMx monitor
```

将 `COMx` 换成设备管理器中实际显示的端口，例如 `COM5`。如需同时烧录并打开监视器，可运行：

```powershell
idf.py -p COMx flash monitor
```

退出监视器按 `Ctrl+]`。若没有日志，先检查 USB1/CH343P 的 COM 口是否枚举成功，再检查 `menuconfig` 的 `Component config → ESP System Settings → Channel for console output` 是否为 UART0。

## How to use example

Follow detailed instructions provided specifically for this example.

Select the instructions depending on Espressif chip installed on your development board:

- [ESP32 Getting Started Guide](https://docs.espressif.com/projects/esp-idf/en/stable/get-started/index.html)
- [ESP32-S2 Getting Started Guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s2/get-started/index.html)


## Example folder contents

The project entry point is [main.c](main/main.c). Other modules live under [main](main).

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
