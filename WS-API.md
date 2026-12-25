# Oliware v0.23.0 汉化 + WebSocket 遥测后台接口文档

本文档对应固件重链接套件中的遥测与控制模块（源码：`zh_cn/zh_cn_ws.cpp`，符号映射：`zh_cn/oli_symbols.h`，编译脚本：`build_zh_cn_ws.sh`）。

## 1. 后台核心功能与安全/省资源设计

1. **硬件安全隔离与符号集中管理**
   - 所有原厂 ABI 符号均统一声明在 `zh_cn/oli_symbols.h`（由 `zh_cn/discover_symbols.py` 生成与校验），`zh_cn_ws.cpp` 不再硬编码 `_k*` 符号。
   - 遥测读取涵盖状态枚举（`OLI_SYM_MACHINE_STATE`）、三路温度与流速（`OLI_SYM_TEMP_FLOW_STATE`）、冲煮设定温度（`OLI_SYM_BREW_TEMP_SETPOINT`）、实时压力/目标值（`OLI_SYM_LIVE_PRESSURE` / `OLI_SYM_LIVE_TARGET`）、蓝牙秤状态（`OLI_SYM_BLE_SCALE_STATE`）、故障码（`OLI_SYM_FAULT_CODE`）、补水状态（`OLI_SYM_BOILER_REFILLING`）、拨片开度（`OLI_SYM_PADDLE_PCT`）、曲线进度与停机原因（`OLI_SYM_CURVE_STEP_IDX` / `OLI_SYM_CURVE_TOTAL_STEPS` / `OLI_SYM_CURVE_ACTIVE` / `OLI_SYM_BREW_STOP_REASON`）、萃取方案库（`OLI_SYM_PROFILE_COUNT` / `OLI_SYM_PROFILE_META` / `OLI_SYM_PROFILE_ACTIVE_IDX` / `OLI_SYM_PROFILE_ACTIVE_NAME` / `OLI_SYM_PROFILE_CURVE`）及机器设置（`OLI_SYM_MACHINE_SETTINGS` / `OLI_SYM_STEAM_ENABLED` / `OLI_SYM_POWER_MODE_A`）。
   - 所有写操作均受 `X-Oliware-Client` 请求头保护，且硬件/方案/NVS 变更统一串行队列至 `loopTask` 主循环执行（除维护计数基线与周末蒸汽策略外均强制要求待机态 `s == 0`）：
     - `POST /api/tare`：蓝牙秤去皮（`OLI_SYM_BLE_SCALE_TARE`）。
     - `POST /api/profile` / `POST /api/profile/edit`：切换方案或修改方案温度/目标液重/预浸/模式/多段曲线（`OLI_SYM_PROFILE_SELECT` / `OLI_SYM_PROFILE_UPDATE` / `OLI_SYM_PROFILE_SET_CURVE`）。
     - `POST /api/steam`：开关蒸汽锅炉、调档（0..7）或设置周末自动蒸汽策略（`OLI_SYM_STEAM_SET_ENABLED` / `OLI_SYM_STEAM_SET_LEVEL_RT` / `OLI_SYM_STEAM_SAVE_LEVEL`）。
     - `POST /api/maintenance`：重置基于原厂 `/o1y/shot_next.bin` 的反冲/除垢/滤芯保养基线（写入独立 NVS 命名空间 `o1y.ZhCfg`）。
     - `POST /api/backup/profiles`：整机方案库 `/o1y/profiles.bin` 原子覆盖恢复（写 `.tmp` + `flush` + LittleFS 原子 `rename`，再调用 `OLI_SYM_PROFILES_RELOAD`）。
   - 默认标准版不写 OTA 分区；开启 `ENABLE_LAN_OTA=1` 时额外提供 `POST /api/ota`（含 15 秒延迟 `esp_ota_mark_app_valid_cancel_rollback` 自动防变砖回滚）。

2. **轻量资源机制**
   - 轮询逻辑通过 `-Wl,--wrap=_Z4loopv` 挂接在主循环 `loop()` 末尾；**mDNS 默认关闭（`ENABLE_MDNS=0`）**以省去 4 KB 任务栈与持续内部堆占用（如需 `oliware.local`，编译时显式传 `ENABLE_MDNS=1`）。
   - 热路径 JSON 格式化全部采用固定栈缓冲（`/ws` 384 B、`/api/ha` 1280 B、`/api/shots` 4096 B，直接调用 `__real_snprintf` 绕过翻译表），避免 `String` 反复分配导致内部 DRAM 碎片化。
   - 空闲无 WS 连接且非导出/OTA 超过 5 秒自动启用 `WIFI_PS_MIN_MODEM` 省电模式；有活动时立即切回 `WIFI_PS_NONE`。
   - **按需扫描 LittleFS**：`/o1y/shots` 与 `/o1y/profiles.bin` 缓存仅在开机首次待机、萃取结束（`s_shots_cache_dirty = true`）或显式带 `?refresh=1` 查询参数时在 `loopTask` 待机态刷新，已移除 30 秒周期性空闲扫描。
   - **按需推送与背压保护**：无 WebSocket 客户端连接时零发包；最多保留 4 个活跃 WS 连接（超额自动清理最旧连接）；每 10 秒发送 `pingAll()` 探测半开死连接，广播前检查 `availableForWriteAll()` / `client.canSend()`，写队列满（`queueIsFull()`）的僵死客户端立即 `close()` 回收，不积压堆内存。
   - **动态降频**：
     - 预浸 / 萃取中（`s = 1` 或 `2`）：**5 Hz**（每 `200 ms` 一帧）
     - 待机 / 收尾 / 热水 / 冲洗等状态：**1 Hz**（每 `1000 ms` 一帧）；`/api/ha` 固定最高 **1 Hz** 更新。

3. **Wi-Fi 常连保活说明（会改变原厂省电断网行为）**
   - 原厂固件在空闲时会自动调用 `WiFi.disconnect(true, false)` + `WiFi.mode(WIFI_OFF)` 关闭 STA。为确保局域网 WebSocket 常连不被踢断，本模块有意拦截上述 STA 空闲关闭调用（仅拦截 `wifioff == true && eraseap == false` 且处于已连 `WIFI_STA` 态，不拦截 `disconnect(false, false)` 换网流程）。
   - 开机 6 秒后以只读方式通过 `Preferences::getBytes`（NVS blob 模式）读取机器已保存的 `o1y.WifiCfg`（`ssid` / `psk`）凭据连接家庭局域网，断线后每 30 秒重新读取 NVS 并重试。
   - **注意事项**：由于保持 STA 常连，原厂菜单中的「关闭 Wi-Fi」不会真正关闭射频；如需彻底断开局域网，请使用 **忘记网络（`eraseap = true`）**（会清空缓存并放行断开）。进入原厂 **AP 固件更新模式（`WIFI_AP`）** 时自动放行并退让，不影响 `192.168.244.1` 刷机与配网。

## 2. 接口清单

服务独立监听在 **`8080`** 端口（不与原厂 `80` 端口更新页冲突）。可在机器设置菜单「关于」副标题直接查看当前局域网 IP（如 `关于本固件 · 192.168.x.x`）。

| 协议与路径 | 用途 | 响应头 / 行为说明 |
| :--- | :--- | :--- |
| `WS ws://<ip>:8080/ws` | 实时曲线数据推送（Web/App 主用） | 建连后立即推送 1 帧；萃取中或待机称豆（重量变动 ≥0.2g 后 3.5 秒）5 Hz、其余状态 1 Hz；单帧 ~210 B 纯文本 JSON；方案/蒸汽变更后当帧立即推送 |
| `GET /api/version` | 固件版本与功能协商 | 返回 `firmware`、`build_time`、`ota` 与 `features`（含 `steam`、`profile_edit`、`maint` 等） |
| `GET /api/diag` | 启动健康、堆碎片与自愈诊断（按需只读） | 返回 `reset_reason`、`uptime_s`、`ts`（SNTP）、`running_slot`/`other_slot` 状态、`wifi_drops`/`wifi_reconnects`/`rssi`/`wifi_ps`、`ble_connected`/`ble_drops`/`ble_reconnects`、`free_heap`/`min_free_heap`、**内部 8-bit DRAM 指标 `int_free`/`int_largest`/`frag_pct`**、`loop_stack_hwm`、待机态 `fs_total`/`fs_free` 及 `restore_status`（`none`/`ok`/`open_err`/`write_err`/`rename_err`/`busy`） |
| `GET /api/live` | 单次实时快照（调试 / 连通测试） | 与 `/ws` 帧结构完全一致，`Cache-Control: no-store`（无通配 CORS） |
| `GET /api/ha` | Home Assistant 友好状态与单杯摘要 | 1 Hz 缓存快照；含 `state_name`、`ready`、`fault`/`fault_name`、`refilling`、`paddle_pct`、`step`/`steps`、`brew_target_c`、机器设置（`steam_enabled`/`steam_level`/`steam_sec`/`steam_weekend_auto`/`steam_default_level`/`power_mode_a`/`eco_min`）、原厂保养计数（`total_shots`/`since_backflush`/`since_descale`/`since_filter`）、当前方案与目标值、网络/内存及 `last_shot`（含 `stop_reason`） |
| `GET /api/steam` | 读取蒸汽锅炉状态与周末自动策略 | 严格精确路径匹配；返回 `enabled`、`level`（0..7）、`default_level`（1..7）、`weekend_auto`、`weekday`（0=周日..6=周六，未授时为 `-1`） |
| `POST /api/steam` | 蒸汽锅炉开关、调档或周末策略设置 | 参数 `enabled=0|1`、`level=0..7`、`weekend_auto=0|1`；严格精确路径匹配、须带 `X-Oliware-Client`、400 ms 限流；调档/开关需待机态并入队返回 `202`，仅改 `weekend_auto` 返回 `200`（NVS 统一由 `loopTask` 落盘） |
| `GET /api/maintenance` | 读取原厂杯数与耗材保养计数 | 严格精确路径匹配；基于 `/o1y/shot_next.bin` 返回 `total_shots`、`since_backflush`、`since_descale`、`since_filter` 及对应 `bf_base`/`ds_base`/`flt_base` |
| `POST /api/maintenance?reset=...` | 重置指定耗材保养计数基线 | `reset=backflush|descale|filter|all`；严格精确路径匹配、须带 `X-Oliware-Client`，更新 `o1y.ZhCfg` 基准（由 `loopTask` 串行写 NVS） |
| `GET /api/profiles` | 读取机内所有萃取方案与曲线步数 | 严格精确路径匹配（子路径返回 `404`）；返回 `{"active":<idx>,"profiles":[{"i":0,"n":"...","m":0|1,"tc":92,"tw":36,"pre":5,"c":[[tgt_x10,dur_s,ramp_s],...]}]}` |
| `POST /api/profile/edit` | 在线修改指定方案参数或曲线 | 参数 `idx`（默认当前）、`tc`(50..98)、`tw`(0..250)、`pre`(0..30)、`m`(0|1)、`steps=tgt10,dur,ramp;...`（最多 5 步，超过 5 步返回 `400`，严格整数校验）；须带 `X-Oliware-Client`、仅待机态、400 ms 限流，入队至 `loopTask` 返回 `202`（仅改 `steps` 时不重复写元数据 NVS） |
| `POST /api/profile?idx=<n>` | 切换机内当前萃取方案 | 严格精确路径匹配；**仅限 POST**、须带 `X-Oliware-Client` 头、仅待机态（`s == 0`）可用、500 ms 限流且单飞防并发（已有排队返回 `409`）；入队至 `loopTask` 后返回 **`202 Accepted`** `{"ok":true,"queued":true,"idx":<n>,"name":"..."}`，待 `loopTask` 执行成功即刻通过 `/ws` 推送更新后的 `pi`/`pf` 供前端确认 |
| `POST /api/tare` | 触发咖啡机已连接蓝牙秤去皮归零 | **仅限 POST**、须带 `X-Oliware-Client` 头、仅待机态（`s == 0`）可用、1 次/秒限流；主循环执行前二次校验待机与秤在线 |
| `GET /api/shots[?refresh=1]` | 列出本机 LittleFS 历史萃取记录 | **固定缓冲内存缓存**（开机、萃取结束或带 `?refresh=1` 标记脏后在 `loopTask` 待机态刷新）；v4 头部文件附带 `no`/`pf`/`dur`/`w`/`tc`/`ts` 元数据 |
| `GET /api/shots/raw?f=<文件名>` | 流式下载单条历史萃取原始 `.bin` | 严格文件名白名单、**仅待机态（`s == 0`）允许下载**，防与录制并发写产生不完整文件 |
| `GET /api/backup/profiles` | 流式下载机内方案库 `/o1y/profiles.bin` | 只读流式导出整机方案库，**仅待机态（`s == 0`）允许下载** |
| `POST /api/backup/profiles` | 原子恢复整机方案库 `/o1y/profiles.bin` | 须带 `X-Oliware-Client`、仅待机态、校验 `version==1`、`1<=count<=25` 与精确长度 `2+count*67`（69..1677 B）；入队返回 `202`，`loopTask` 写 `/o1y/profiles.tmp` + `flush` 后原子 `rename` 覆盖并调用 `OLI_SYM_PROFILES_RELOAD`，结果反映在 `/api/diag` 的 `restore_status` |
| `GET /api/backup/manifest[?refresh=1]` | 获取整机只读备份清单 | **内存缓存**返回 `{"profiles_sz":...,"shots":[...]}`；支持 `?refresh=1` 触发待机态缓存刷新 |
| `GET /api/flash/partitions` | 查看 Flash 分区表与当前运行分区 | 返回 `flash_size`、`running` 及全部分区（label、地址、大小、是否允许导出） |
| `GET /api/flash/dump?part=<目标>` | 只读流式备份固件或分区表（固定 `Content-Length`） | `<目标>` 支持 `parttable`（校验 `0xAA 0x50` 的 4 KB 分区表）、`bootloader`（32 KB）、`running` 及分区表实际 `label`；标准版**禁止 `nvs`/`full`**；OTA/全盘导出构建中导出 APP/`full`/`nvs` 须传对应 Token；仅待机态单连接可用且与 OTA 互斥 |
| `GET /` | 默认入口跳转 | 返回 `302 Found` 自动重定向到 `/mon` |
| `GET /mon` | 内置单文件控制台 SPA | `Content-Type: text/html; charset=utf-8`、`Content-Encoding: gzip`、`Cache-Control: no-cache`、`ETag`（支持 `304`）；gzip 驻留 Flash（DROM）零堆 RAM 拷贝，内含 WS 分状态看门狗（萃取 1.5 s / 待机 3.0 s / 切回前台 1.2 s 立即重连）、实时仪表盘（含萃完液重保持）、蒸汽开关/档位与周末自动策略、耗材保养计数与重置、方案切换/预览/在线调参/备份恢复、方案中文别名映射表、故障告警条、去皮、机内 `.bin` 回放、单条萃取记录分享/导入、本地 IndexedDB 豆仓/JSON 互通与 AI 诊断 |
| `POST /api/ota` | 局域网直刷固件（**默认关闭**，开启时强制要求 `LAN_OTA_TOKEN` ≥8 字符） | 须传 `Content-Type: application/octet-stream` 与 `X-Ota-Token`；自定义 `AsyncWebHandler` 屏蔽表单解析防 OOM；互斥锁单飞 + 15 s 超时自动 `esp_ota_abort` + 写入前后双次待机检查 + **`esp_ota_end()` 整镜像校验**通过后切换启动分区 |

> **AP 固件更新模式退让**：当机器进入原厂 SoftAP 模式（`WIFI_AP`）时，8080 端口所有 HTTP 端点统一返回 `503`（若启用了 mDNS 则自动释放），不与 `192.168.244.1` 刷机流程争用资源。
>
> **局域网隐私边界**：本后台无独立账号鉴权，已移除所有通配 `*` CORS 头以防公网网页跨站访问；为兼容双击离线打开 `cuizhi-web.html`（`file://`），仅在控制台常用端点对 `Origin: null` 放行响应头及 `OPTIONS` 预检（`/api/ota` 与 `/api/flash/dump` 严格禁止跨域）。仅建议在受信任的家庭局域网内使用，请勿映射到公网。

> [!CAUTION]
> **整片 16 MB Flash 在线导出（`?part=full`）风险警告**：
> - 实机测试表明，通过 HTTP 持续导出完整 16 MB Flash（耗时约 2–5 分钟）会长时间高负荷占用 SPI Flash 总线并拖慢主循环 PID 温控，**极易触发原厂加热异常/高温保护告警（如 `Steam heater can't reach temperature`）或下载超时中断**。
> - **强烈推荐改用轻量分段备份**：仅导出 `bootloader`（32 KB）+ `parttable`（4 KB）+ `nvs`（20 KB）+ `otadata`（8 KB），合计仅 **64 KB**、1 秒内完成、不会干扰加热控制；应用固件本体直接保留官方或本地编译的 `.bin` 即可。
> - 如确需完整 16 MB 整片备份，请在**拔掉咖啡机市电并冷却后**使用串口 `esptool read_flash` 读取。若在线导出不慎触发温控保护告警，关闭机器电源重启即可恢复。
> - `nvs` 与 `full` 镜像包含明文 Wi-Fi 凭据、激活信息与蓝牙绑定密钥，**严禁公开分享或上传至公开仓库**。

## 3. JSON 数据结构

`/ws` 推送帧与 `/api/live` 返回体结构完全一致。

### 示例

```json
{"s":2,"b":93,"g":92,"st":128,"bt":92,"p":8.90,"f":2.10,"sc":1,"w":36.2,"t":12400,"pi":2,"pf":"9bar Classic","tm":0,"tp":9.00,"fl":0,"rf":0,"pad":100,"cs":2,"ts":4,"se":1,"sl":3,"sw":0}
```

### 字段说明

| 字段 | 类型 | 单位 / 范围 | 含义 |
| :--- | :--- | :--- | :--- |
| `s` | `int` | `0..5` | 机器 / 冲煮状态枚举（详见下表） |
| `b` | `uint` | `°C` | 锅炉实测温度 |
| `g` | `uint` | `°C` | 冲煮头实测温度 |
| `st` | `uint` | `°C` | 蒸汽锅炉实测温度 |
| `bt` | `uint` | `°C`（`50..98`） | 冲煮设定目标温度 |
| `p` | `float` | `bar`（`0.00–25.00`） | 实时压力（保留 2 位小数，异常值裁剪归零） |
| `f` | `float` | `ml/s`（`0.00–50.00`） | 实时泵流速（保留 2 位小数，异常值裁剪归零） |
| `sc` | `0 \| 1` | 布尔标志 | 咖啡机是否已连接蓝牙秤（`1` 已连接，`0` 未连接） |
| `w` | `float` | `g`（`-500.0–3000.0`） | 咖啡机蓝牙秤实时重量（保留 1 位小数，未连秤时为 `0.0`） |
| `t` | `uint` | `ms` | 本次预浸 + 萃取累计毫秒数（进入 `s=1/2` 计时，`s=3` 锁存，其余清零） |
| `pi` | `int` | `-1..24` | 当前激活的萃取方案索引（`-1` 表示未知） |
| `pf` | `string` | 最长 23 字节 | 当前激活的萃取方案名称（手动模式回退 `"Manual"`） |
| `tm` | `0 \| 1` | 控制模式 | 当前方案目标模式：`0` = 压力（bar），`1` = 流速（ml/s） |
| `tp` | `float` | `bar` 或 `ml/s` | 实时目标压力或目标流速（随 `tm` 决定单位） |
| `fl` | `uint` | `0..9` | 故障码（`0` 无故障，详见下表） |
| `rf` | `0 \| 1` | 布尔标志 | 锅炉是否正在自动补水（`1` 补水中） |
| `pad` | `uint` | `0..100`（`%`） | 手动拨片实时开度百分比 |
| `cs` | `uint` | `0..5` | 当前执行的曲线步序号（1-based；未运行曲线时为 `0`） |
| `ts` | `uint` | `0..5` | 当前方案曲线总步数（手动模式为 `0`） |
| `se` | `0 \| 1` | 布尔标志 | 蒸汽锅炉加热是否开启（`1` 开启，`0` 关闭） |
| `sl` | `uint` | `0..7` | 当前蒸汽档位（`0` 关闭，`1..7` 功率档位） |
| `sw` | `0 \| 1` | 布尔标志 | 周末自动蒸汽策略是否开启（`1` 开启，`0` 关闭） |

### 状态枚举 `s`

| 值 | 状态含义 | 推送频率 | 客户端自动录制建议 |
| :--- | :--- | :--- | :--- |
| `0` | 待机 | 1 Hz | 不录制 |
| `1` | 预浸 | 5 Hz | 开始 / 持续录制萃取曲线 |
| `2` | 萃取中 | 5 Hz | 开始 / 持续录制萃取曲线 |
| `3` | 萃取结束（泄压收尾） | 1 Hz | 立即结束录制并保存本杯曲线 |
| `4` | 热水 | 1 Hz | 不录制 |
| `5` | 冲洗 | 1 Hz | 不录制 |

> 注：蒸汽棒为独立控制回路，开启蒸汽不会改变 `s`，因此打奶泡不会误触发萃取录制。

### 故障码枚举 `fl`（`/api/ha` 中对应 `fault_name`）

| 值 | `fault_name` | 含义 |
| :--- | :--- | :--- |
| `0` | `none` | 无故障 |
| `1` | `tank_empty` | 水箱缺水 |
| `2` | `boiler_not_heating` | 锅炉不加热 |
| `3` | `group_not_heating` | 冲煮头不加热 |
| `4` | `steam_not_heating` | 蒸汽不加热 |
| `5` | `sensor_boiler` | 锅炉温度传感器故障 |
| `6` | `sensor_group` | 冲煮头温度传感器故障 |
| `7` | `sensor_steam` | 蒸汽温度传感器故障 |
| `8` | `power_fault` | 电源故障 |
| `9` | `boiler_overheat` | 锅炉过温保护 |

### 停机原因 `last_shot.stop_reason`（`/api/ha`）

`none`、`paddle`（拨片归零）、`scale`（蓝牙秤到重停机）、`tap`（屏幕点击停止）、`volume_limit`（水量上限）、`tank_empty`（水箱缺水）、`curve_finished`（曲线执行完毕）。

## 4. 构建、局域网直刷与符号迁移

### 标准版（不含局域网 OTA，默认关闭 mDNS，日常推荐）

```bash
cd relink-kit-v0.23.0
./build_zh_cn_ws.sh 18,22,26 4
# 产物: out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-18-22-26.bin
# 如需启用 mDNS (oliware.local): ENABLE_MDNS=1 ./build_zh_cn_ws.sh 18,22,26 4
```

### 调试直刷版（开启 `POST /api/ota`，建议始终自定义强口令且仅在调试期使用）

```bash
cd relink-kit-v0.23.0
ENABLE_LAN_OTA=1 LAN_OTA_TOKEN=<your-secret-token> ./build_zh_cn_ws.sh 18,22,26 4
# 产物: out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-ota-18-22-26.bin

# 机器已刷入 OTA 版且处于待机态后，一行局域网直刷（必须带 Content-Type: application/octet-stream）：
curl -X POST http://<machine-ip>:8080/api/ota \
  -H "Content-Type: application/octet-stream" \
  -H "Expect:" \
  -H "X-Ota-Token: <your-secret-token>" \
  --data-binary @out-zhCN-ws/Oliware-v0.23.0-zhCN-large-ws-ota-18-22-26.bin
```

> **安全提示**：局域网 OTA 走明文 HTTP 且无厂商签名/自动回滚，调试完毕建议刷回默认关闭 OTA 的标准版固件。

### 一键全量构建与自动化校验

```bash
cd relink-kit-v0.23.0
./verify.sh 18,22,26 4
```

自动执行三套固件重编（纯汉化 / WS 标准 / WS+OTA）→ `esptool image_info` 校验 → 泄漏断言（标准版不含 `/api/ota` 与 token）→ `esp_ota_end` 链接断言 → `discover_symbols.py` 全部符号自检（LVGL 9 项 + 遥测/方案/蒸汽/设置/UI 33 项）→ SHA-256 清单。

## 5. 免责声明、安全与法律说明

### 硬件与安全警示

意式咖啡机内部涉及 **市电高压（110–240 V AC）、高压热水（最高 12+ bar）与过热蒸汽（最高 200°C+）**。

- 本项目按 **“现状”（"AS IS"）** 提供，不附带任何明示或暗示的担保。**自行重链接、刷写及运行修改版固件的一切风险与后果均由使用者自行承担。**
- 尽管本扩展模块仅通过标准重链接钩子挂接 UI 翻译与局域网遥测/控制接口，但与原厂固件运行在同一 MCU 进程中；任何改动、异常断电或不当操作（如热机在线读取 16 MB 整片 Flash）均可能影响实时控制或触发保护告警，甚至导致无法再次通过软件刷机。
- 刷写非官方签名固件可能导致设备官方保修失效。加热或萃取时切勿无人看管；首次刷入后请务必确认温控截止、压力读数、缺水保护与待机安全逻辑工作正常。
- 作者及贡献者不对因使用或误用本代码导致的任何人身伤害（包括烫伤或触电）、财产损失、数据丢失或硬件损坏承担任何责任。

### 法律与合规声明

- 本扩展代码基于上游公开的 relink kit 机制构建，与原厂（Oliware / WPM）无任何隶属、授权或背书关系。
- **仅限个人学习与非商业自用**：严禁任何商业使用、倒卖或收费刷机。本仓库**不分发**任何原厂闭源固件二进制（`.bin` / `.o` / `.a`）、商业字体或用户 NVS 数据；使用者须遵守上游 `FIRMWARE-LICENSE.txt` 与各开源组件许可协议，自行承担本地重链接及使用产生的全部安全与法律责任。
