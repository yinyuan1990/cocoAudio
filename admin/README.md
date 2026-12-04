# 心声 管理后台（Vue 3 + Vite）

对接心声服务器的管理 API（`/api/*`）与实时事件（`/admin` WebSocket）。

## 功能（基础版）
- 概览：在线设备数、App 连接数、进行中通话数、运行时长
- 服务器模式一键切换：echo / relay
- 在线设备列表：在线时长、通话状态
- 对设备下发指令：WiFi 扫描、音量、切 WiFi/4G、复位、踢下线
- 实时事件日志
- App 更新：上传 APK、填最新版本号 / 最低允许版本号（强制更新）、更新说明；查看在线 App 各自版本

## 运行
```bash
cd admin
npm install
npm run dev        # 打开 http://localhost:5173
```
顶部输入服务器地址（默认 `http://47.112.149.119:40000`）后点“连接”。

## 构建部署
```bash
npm run build      # 产物在 dist/，可用任意静态服务器托管
```

## 依赖的后端接口
| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/stats` | 概览 + 设备列表 |
| GET | `/api/logs` | 最近事件日志 |
| POST | `/api/mode` | `{mode:"echo"\|"relay"}` 切换模式 |
| POST | `/api/command` | `{device_id,type,...}` 向设备下发指令 |
| POST | `/api/kick` | `{device_id}` 断开设备 |
| GET/POST | `/api/app/update` | App 更新配置：读 `{config:{android,ios}, online:[…]}` / 写 `{platform, versionCode, versionName, minVersionCode, url, notes, size}`（`{platform, clear:true}` 撤销） |
| POST | `/api/app/apk?name=x.apk` | 原始二进制上传 APK（body 即文件），返回公开下载 `url` |
| GET | `/api/app/apk/list` · POST `/api/app/apk/delete` | 已上传 APK 列表 / 删除 |
| GET | `/app/update?platform=android&version_code=N` | **公开**（无 token），App 版本检查，返回 `update/force/url/notes` |
| GET | `/app/dl/<文件名>.apk` | **公开**，APK 下载 |
| WS | `/admin` | 实时推送 hello/log/event |

App 端：`connect_app` 带 `version_code`，服务器需要时回 `{"type":"app_update", version_code, version_name, min_version_code, url, notes, size, update, force}`；后台改配置时也会即时推给在线 App。
