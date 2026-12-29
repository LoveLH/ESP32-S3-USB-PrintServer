# 对象存储 OTA 升级通道（stable）

适用固件：ESP32-S3 USB 打印服务器（4 MB Flash、min_spiffs、双 app OTA 分区）。这只是 **在线升级基础设施**，没有配置真实对象存储、签发正式固件或自动升级客户设备。默认未配置，网页会显示“厂商尚未配置在线升级通道”，原手工网页升级仍可用。

## 推荐架构

设备主动访问厂商的 HTTPS 域名，仅需外网读取；无需升级服务、云函数、设备端 OSS/COS/S3 AccessKey 或长期签名 URL。建议为固件发布桶配置专用 HTTPS 域名；阿里云 OSS、腾讯云 COS、华为云 OBS 或 S3 兼容存储均可。若选择 CDN，关闭 gzip/动态转换、重定向及过期的清单缓存。桶中**只放可公开下载的发布物**，读权限与发布写权限严格分离；私钥永不上传桶、不放源码、不进设备固件。

示例对象：
```text
https://updates.example.com/printserver/stable/manifest.v1
https://updates.example.com/printserver/releases/2.10.0/<64位SHA256>.bin
```

固件文件名称是 SHA-256，上传后永不覆盖；建议 firmware 使用 `Cache-Control: public,max-age=31536000,immutable`，manifest 使用 `Cache-Control: no-store`（至少很短 TTL），两者均应支持 HTTP 200、明确 Content-Length、原样二进制。设备拒绝跨域/跳转、HTTP、chunked、压缩、错误长度、错误产品型号、未知通道以及降级。

## 1. 厂商创建离线签名密钥

在可信离线环境创建专用签名 P-256 私钥，建议加密保存（OpenSSL 会要求 passphrase）：

```sh
umask 077
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:prime256v1 -aes-256-cbc \
  -out ~/offline-ota-signing-private.pem
openssl pkey -in ~/offline-ota-signing-private.pem -pubout -out ota-public.pem
```

备份私钥并限制发布人员访问。只有 public key 可嵌入固件。用独立账号的写权限上传对象，不要将云凭据写进此仓库。首次销售前稳定配置生产公钥和 TLS 信任根；此版本不支持远程公钥轮换，如须更换，请通过仍信任的旧密钥发布含新公钥的签名固件，并规划过渡后再撤旧密钥。

## 2. 配置设备（工厂编译时）

在草图根目录新建 `ota_channel_local.h`（已在 .gitignore 中）。模板：

```cpp
#pragma once
#define OTA_MANIFEST_URL "https://updates.example.com/printserver/stable/manifest.v1"
#define OTA_ROOT_CA_PEM \
"-----BEGIN CERTIFICATE-----\n" \
"...可信根 CA 的真实 PEM 各行...\n" \
"-----END CERTIFICATE-----\n"
#define OTA_SIGNING_PUBLIC_KEY_PEM \
"-----BEGIN PUBLIC KEY-----\n" \
"...前面生成的 ota-public.pem 各行...\n" \
"-----END PUBLIC KEY-----\n"
// 可按部署网络配置可信 NTP 服务：
// #define OTA_NTP_SERVER "ntp.example.com"
```

不要把服务器 leaf cert 当 CA；获取对象存储域名证书链对应的可信根 CA 并独立校验。如证书链更换，需要有兼容更新计划。所有配置为空才是默认无在线升级；三项缺一则禁用。TLS 会验证主机名、证书日期和 CA，不允许 insecure；设备未有有效时间时从 NTP 校时，网络不允许校时时检查更新失败（不会跳过认证）。生产域名和公钥尚未提供，配置样例不能直接用于上线。

## 3. 打包、签名、上传

1. 完成真实打印机、网络抖动和 OTA 电源中断测试，正式发布时修改 `config.h` 的 `FW_VERSION` 为稳定版本，例如 `2.10.0`，按 4 MB + min_spiffs OTA 分区编译 ESP32S3（见项目 README）。
2. 选出应用固件 `ESP32S3_PrintServer_v2.ino.bin`，**不要**使用 bootloader、partition table、merged.bin 或含其他分区的整片镜像。核对开发板 Flash/PSRAM、应用版本及签名公钥配置。下面脚本只初筛 ESP32-S3 镜像头、大小和配置版本，不代替实际镜像验证与验收。
3. 运行（需要 Python 3 和 OpenSSL）：

```sh
python3 tools/package_ota_release.py \
  --firmware /path/to/ESP32S3_PrintServer_v2.ino.bin \
  --version 2.10.0 \
  --key ~/offline-ota-signing-private.pem \
  --prefix /printserver \
  --output release-staging
```

4. 先上传 `release-staging/printserver/releases/...` 中的 immutable .bin，使用公网 HTTPS 下载核对字节、SHA-256 和 Content-Length。然后再上传/覆盖 `printserver/stable/manifest.v1`；本脚本仅在本地生成发布物，不自动上传、不获得任何商用账户权限。
5. 先在少数测试机点击“检查更新”，确认版本、签名及显示。再点击“安装”。确认设备重启后显示新版本，重新登录、测试 USB 重新枚举和连续多用户打印，再推广。

## 4. 清单协议

严格 ASCII、固定 LF 换行、字段顺序固定，不允许额外字段或空白。下面的 hash/size/signature 仅用于格式说明：

```text
ESP32-PRINT-OTA-V1
model=esp32s3-usb-printserver-ota4m
channel=stable
version=2.10.0
size=1234567
sha256=<64位小写十六进制>
path=/printserver/releases/2.10.0/<相同的64位sha256>.bin
signature=<OpenSSL ECDSA P-256 DER 签名的小写十六进制>
```

签名覆盖从第一行到 `path` 行最后的 LF 的**原始字节**，不含 signature 行。清单最大 2048 B；版本只允许严格三段式稳定版本，数值比较；`2.10.0` 高于 `2.10.0-dev`，低版本及相同稳定版本不会安装。即使 TLS 源被错误配置或镜像被篡改，仍需通过**内置厂商公钥签名、签名内镜像长度、SHA-256**，最后通过 ESP-IDF 镜像校验才允许设置备用分区为启动分区。设备不会自动安装，不上传打印/设备信息。

## 5. 用户界面和 API

- GET `/api/ota/status`：登录后可查状态，含 configured/busy/available/currentVersion/latestVersion/state/progress/message。
- POST `/api/ota/check`：必须登录并改掉默认密码，初步检查 Wi-Fi 和打印通道空闲，异步检查。状态为 checking/current/available/error，检查结果有效 10 分钟。
- POST `/api/ota/install`：同上，表单 `version=2.10.0` 必须与刚检查并向用户展示的版本一致；只允许明确确认的版本。不允许在打印中、等待队列非空、USB/IP 接管、待恢复、维护操作或 Wi-Fi 切换时开始安装。
- 安装时原子锁定打印通道，后台任务到安全边界暂停，USB 回读传输必须排空。下载失败/超时、长度错误、SHA-256 不一致、写分区或镜像校验失败均取消写入，不主动重启，恢复打印接单。成功后短暂显示 rebooting，重启访问管理页。打印客户端安装期间需等待或重试。
- 手工网页上传仍提供恢复路径：管理员改掉默认密码后可以选本地 bin，不能与在线更新/打印同时运行；其来源由管理员负责（不像在线通道一样验证发布签名）。Arduino IDE 网络 OTA 默认禁用（旧版默认无密码）；仅调试机显式开启 `OTA_IDE_ENABLED` 并设置非空 `OTA_PASSWORD`，不要在客户设备部署此旧路径。生产环境只留登录保护的网页路径与签名在线通道。

**边界**：备用 app 分区写入期间不会先切换启动分区，因此传输或写入过程中断通常仍能启动旧映像，但固定的 Arduino ESP32 3.3.10 SDK 开启了 app rollback 选项，但 core 默认启动钩子会过早标记映像有效；已有设备的 bootloader 配置也可能不同。因此尚未证明实际自检/自动回滚闭环，不能承诺新固件首次启动即崩溃时自动恢复。正式上线前应做断网、断电、旧固件回退和 USB 设备重新枚举真机测试；保留 USB 串口刷机回收路径。签名清单是应用层真实性与完整性校验，不等同于芯片 secure boot、硬件防降级或物理防刷写。
