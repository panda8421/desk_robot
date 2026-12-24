# ESP32-C61-DevKitC-1 开发板参考

来源：乐鑫官方用户指南
（https://docs.espressif.com/projects/esp-dev-kits/zh_CN/latest/esp32c61/esp-dev-kits-zh_CN-master-esp32c61.pdf）

## 板卡概况

| 项目 | 内容 |
|------|------|
| 开发板 | ESP32-C61-DevKitC-1 |
| 模组 | ESP32-C61-WROOM-1（PCB 板载天线） |
| 无线 | 2.4GHz Wi-Fi 6 + BLE 5 |
| 存储 | Flash 最大 8MB，PSRAM 最大 2MB（视模组配置） |
| 板载稳压 | 5V→3.3V LDO |
| 板载 LED | 可寻址 RGB LED，由 GPIO8 驱动 |

## 供电方式（三选一）

1. **USB Type-C 供电**（默认，推荐调试期使用）
2. **5V + GND 排针供电** ← 本项目采用：Mini360 输出 5V 接此排针
3. 3V3 + GND 排针供电（绕过板载 LDO，本项目不用）

注：3V3 供电方式需移除 J5 跳帽；J5 排针用于测量模组电流（出厂默认带跳帽）。

## 两个 USB Type-C 口的区别

| 接口 | 走向 | 用途 |
|------|------|------|
| USB-to-UART 口 | 经桥接芯片到 UART0（GPIO10/11） | 烧录、日志（传统方式） |
| ESP32-C61 USB 口 | 芯片原生 USB（GPIO12/13） | 烧录、日志、**USB-Serial-JTAG 调试**，USB 2.0 全速 12Mbps |

本项目 console 使用原生 USB 口（USB-Serial-JTAG REPL），见 main/main.c。

## 排针引脚总表

### J1 排

| 序号 | 名称 | 说明 |
|------|------|------|
| 1 | 3V3 | 3.3V 电源 |
| 2 | RST | 复位/使能 |
| 3 | GPIO4 | ADC1_CH2, FSPIWP |
| 4 | GPIO5 | ADC1_CH3 |
| 5 | GPIO6 | FSPICLK |
| 6 | GPIO7 | ⚠️ strapping，FSPID |
| 7 | GPIO0 | XTAL_32K_P |
| 8 | GPIO1 | ADC1_CH0, XTAL_32K_N |
| 9 | GPIO8 | ⚠️ strapping，板载 RGB LED |
| 10-11 | NC | 空脚 |
| 12 | GPIO2 | FSPIQ |
| 13 | GPIO3 | ADC1_CH1, FSPIHD |
| 14 | 5V | 5V 电源 |
| 15 | GND | 接地 |
| 16 | NC | 空脚 |

### J3 排

| 序号 | 名称 | 说明 |
|------|------|------|
| 1 | GND | 接地 |
| 2 | GPIO11 | UART0 TX |
| 3 | GPIO10 | UART0 RX |
| 4 | GPIO24 | 空闲 GPIO |
| 5 | GPIO23 | 空闲 GPIO |
| 6 | GPIO22 | 空闲 GPIO |
| 7 | NC/14 | 模组含 PSRAM 时此脚被占用，不可用 |
| 8-10 | NC | 空脚 |
| 11 | GPIO9 | ⚠️ strapping |
| 12 | GND | 接地 |
| 13 | GPIO13 | USB D+，⚠️ 原生 USB 占用 |
| 14 | GPIO12 | USB D-，⚠️ 原生 USB 占用 |
| 15 | GND | 接地 |
| 16 | NC | 空脚 |

⚠️ Strapping 引脚（GPIO7/8/9）：上电瞬间电平决定启动模式，外接电路（含 I2C 上拉）可能干扰启动，避免使用。

## 本项目引脚分配

### 已保留（不可挪用）

| 引脚 | 保留原因 |
|------|----------|
| GPIO12/13 | 原生 USB（console REPL + JTAG） |
| GPIO10/11 | UART0 烧录/日志兜底 |
| GPIO7/8/9 | strapping（GPIO8 另挂板载 LED） |

### I2C 总线（接 2 × PCA9685）

| 信号 | 引脚 | 状态 |
|------|------|------|
| SDA | GPIO4 | ✅ 已确认并实测通过（OLED @50kHz） |
| SCL | GPIO5 | ✅ 已确认并实测通过（OLED @50kHz） |

### 空闲可用（后续扩展）

GPIO0、GPIO1、GPIO2、GPIO3、GPIO6、GPIO22、GPIO23、GPIO24

（GPIO0/1 为 32K 晶振复用脚，普通用途不受影响）
