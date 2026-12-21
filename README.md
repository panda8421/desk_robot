# Desk Robot Monorepo

桌面机器人多工程仓库，每个子目录是一个独立的 ESP-IDF 工程，拥有各自的 sdkconfig、分区表与构建环境。

## 工程一览

| 目录 | 板子 | 定位 | IDF 版本 |
|---|---|---|---|
| `desk_robot_s3/` | ESP32-S3（16MB Flash / 8MB PSRAM） | 语音桌面机器人：云端 AI 对话（ASR/LLM/TTS）+ 云台 + 表情 + BLE 六足控制 | v5.3 / v5.5（`env55.sh`） |
| `hexapod_c61/` | ESP32-C61 模组（2MB PSRAM） | 六足机器人：BLE 六足控制 + 控制台框架，WiFi/语音待扩展 | v5.5（`env55.sh`） |

`env55.sh` 含个人绝对路径，不入库；换机器后参照 desk_robot_s3 里的同款脚本自建。

## 构建

```bash
# S3 工程（系统默认 v5.3 环境即可；用 v5.5 时先 source env55.sh）
cd desk_robot_s3 && idf.py build

# C61 工程（必须 v5.5：C61 从 v5.5 起支持）
cd hexapod_c61 && source ./env55.sh && idf.py build
```

## 约定

- `sdkconfig` 直接入库（含 WiFi 密码明文，仓库保持私有），保证跨机器构建一致
- `reference/` 厂商资料与参考项目，不入库；要借鉴时复制到对应工程 `components/` 改造
- 两工程共享的小模块（如 GoBLE 包协议、命令解析）目前各自维护副本，稳定后再考虑抽到仓库级 `shared_components/`

## 分支与历史

历史提交中工程文件位于仓库根目录，2026-12-21 起迁入 `desk_robot_s3/`。
