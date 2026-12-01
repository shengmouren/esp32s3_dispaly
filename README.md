# ESP32-S3 触摸录音与无线连接

目标板为 **LCDwiki ES3C35P / ES3C35P-NS**。商品截图的 N16R8、3.5 英寸 ST77922、320×480 QSPI 屏和触摸区域尺寸与该系列厂商资料吻合。两款套装的区别是是否附带喇叭。请对照厂商实物图或板背丝印确认版本。

| 通路 | 本工程使用的接线 |
| --- | --- |
| ST77922 显示 | QSPI，CS 10、CLK 12、D0～D3 分别为 11、13、14、9。背光 41 高电平点亮，屏幕复位与 EN 共用 |
| 电容触摸 | 与音频共用 I²C，SDA 38、SCL 39，7 位地址 0x55，复位 48。程序读取控制器报告的所有触点槽，使用第一个有效触点 |
| ES8311 麦克风与扬声器 | I²C 7 位地址 0x18。I²S MCLK 17、BCLK 18、WS 21、ESP 输出 15、ESP 输入 16，功放使能 1 低有效 |
| microSD / TF 卡 | 4 位 SDMMC，CLK 5、CMD 4，D0～D3 分别为 6、7、2、3 |

## 构建

用 VS Code 打开此目录，从命令面板运行 `ESP-IDF: Open ESP-IDF Terminal`，或打开 ESP-IDF 6.1.1 PowerShell。首次构建需要联网下载组件。项目默认目标为 `esp32s3`。

```powershell
idf.py build
```

用 Type-C 数据线连接板子，当前设备端口为 `COM3`。烧录会更新应用和分区表，应用分区为 4 MiB。USB 日志使用芯片内置的 USB Serial/JTAG 接口。

```powershell
idf.py -p COM3 flash monitor
```

## 上板验收

屏幕使用 480×320 横屏布局。启动图居中等比显示，首页左侧保留徽标，右侧为录放和存卡按钮。LVGL 在显示端旋转 90°，并对触摸控制器上报的原始 320×480 坐标做同一套坐标映射。

1. 断电插入 TF 卡，接好喇叭，再上电。屏幕先在白底中央显示用户提供的完整徽标，再进入录音和无线连接首页。初始化后，屏幕显示 `Ready to record` 和卡的剩余容量或挂载状态。
2. 按下 **Record 3 s** 就可以说话。屏幕应显示 `Recording... speak now`，约 3 秒后显示 `Recorded 3 s` 和峰值占满量程的百分比。
3. 点击 **Play** 回放录音，屏幕随后显示 `Playback complete`。再次录音会替换内存中的片段。点击 **Save WAV** 可将当前片段保存到 TF 卡根目录，文件从 `REC00001.WAV` 起编号，已有文件会保留。每段为 16 kHz、16 位、单声道 PCM WAV，共 96,044 字节。启动图嵌在固件里，取出卡也能显示。
4. 若峰值始终为零，检查麦克风开孔和串口中的 ES8311 报错。若峰值随说话变化但回放无声，检查喇叭插头。若屏幕或触摸没有响应，完全断电再上电，查看串口中的 QSPI、触摸 0x55 和音频 0x18 初始化日志。

TF 卡支持 FAT32 和 exFAT。固件按原有文件系统挂载，卡上的文件会保留。需要拔卡时，等保存完成后再关机取卡。

## 语音音量

默认回放音量为 79/100，麦克风的 ES8311 输入增益设为 36 dB。需要重新调校时，可修改 `main/voice_io.c` 中的 `SPEAKER_VOLUME` 和 `mic_gain_db`。

每段录音先经过 80 Hz 高通滤波，再根据有效音量计算整段增益。轻声片段最多放大 3 倍，输出峰值限制为满量程的 90%。低于活动阈值的安静片段保持原增益。屏幕显示处理后的峰值，USB 日志同时给出此次软件增益和原始录音触及满量程的采样数；近讲时若反复出现大量满量程采样，可将麦克风增益降回 30 dB。

## 触屏连接

- **Wi-Fi** 打开附近的 2.4 GHz 热点列表。点击开放热点即可连接，个人加密热点会弹出屏幕键盘，输入密码后点 **Join**。支持 WPA、WPA2、WPA3 个人网络。连接成功后页面显示热点名和 DHCP 分配的 IP。
- **Bluetooth LE** 显示正在广播、允许连接的 BLE 外设。点击一项建立 BLE 连接。无名称或重名的外设可通过地址和信号强度区分。此版本提供 BLE 链路连接，业务数据收发需按外设的 GATT 服务接入。ESP32-S3 支持低功耗蓝牙，传统蓝牙耳机的 A2DP 音频超出芯片能力。
- 点 **Scan** 刷新列表，连接过程中可点 **Cancel**，连接成功后可点 **Disconnect**。**Back** 返回首页并保留当前连接。上电时自动扫描，连接目标由用户选择。Wi-Fi 配置仅保留在本次运行的内存中。

### 百将 USB 插座 Mesh 2.0

蓝牙页面将本机配置的插座显示为 **My USB switch (TDQ5)**，置于扫描列表首位。地址取自用户在米家查询的设备信息。对于同型号的其它插座，板子可凭产品 ID 38622 的小米 MiBeacon 广播识别，并显示 **Baijiang USB TDQ5**。仅收到不可连接的广播时显示 **Broadcast only**。

要指定自己的插座，在编译前创建 `main/tdq5/local_address.h`，将米家显示的蓝牙地址按字节倒序填入。例如，地址 `02:11:22:33:44:55` 对应下面一行。这个本地配置文件已由 Git 忽略。省略它也能编译、扫描蓝牙设备和使用语音功能。

```c
#define TDQ5_OWN_ADDRESS_LE {0x55, 0x44, 0x33, 0x22, 0x11, 0x02}
```

点击可连接的插座，板子会读取公开的 GATT 服务，并枚举小米 FE95 服务下的特征。USB 日志记录每个特征的 UUID 和属性。本机配置的插座随后进入控制页面，重新连接可再做一次检查。若连接中断，屏幕显示连接时长及蓝牙原因码。

本机在 COM3 上连续两次连接这只 TDQ5，均发现 GAP、GATT 和 FE95 三个服务。FE95 有 9 个特征，其中 `0010`、`0016`、`001A`、`001B` 均声明支持无响应写入和通知，与[台灯参考项目的登录和控制特征](https://github.com/linyuxuanlin/mjtd04yl-esphome-gateway/blob/1b6fe57784f0f91142e80d194d922226d9c48f68/esphome/components/mijia_mesh_light/mijia_mesh_light.h)对应。两次均只读取特征声明，随后在约 19.8 秒收到对端断开（HCI 0x13）。此前两次曾分别在 4.1 秒与 3.4 秒报告链路超时（HCI 0x08）。此次没有配置插座的设备登录密钥，认证和 USB 供电切换仍待实测。

固件现已加入实验性的 TDQ5 控制端。选中 **My USB switch (TDQ5)** 后，它会协商 ATT MTU，并订阅登录与数据通道。本机已实测 5 个通知订阅都收到成功回执，ATT MTU 为 116。没有设备密钥时屏幕会提示检查 TF 卡上的 `TDQ5.KEY`，开关按钮保持禁用。板上独立测试通过了密钥协商与派生、AES-CCM 已知向量、篡改数据拒绝及 USB 开关属性报文检查。独立测试使用本地临时数据。

如果已通过机主授权获得这只插座专属的 32 字节 `gatt_ltmk`，将其写入 TF 卡根目录的 `TDQ5.KEY`。文件内容为 64 个十六进制字符，可带一个结尾换行。此文件是明文设备凭据，请由机主保管 TF 卡。插入 TF 卡并启动板子，在蓝牙页点选自己的插座，板子会通过 BLE 登录。此功能限定为本机已配置的插座地址。

登录完成后固件会读取 USB 供电状态。**Read** 刷新，**USB ON** 与 **USB OFF** 只操作服务 2、属性 1。切换后固件会从插座读回状态。服务 6、属性 1 是面板指示灯。当前实机验证到通知订阅和缺少凭据时的处理，TDQ5 的认证成功和 USB 供电切换仍待机主凭据验证。[型号与属性规格](https://home.miot-spec.com/zh-hant/spec/zhiee.plug.tdq5) · [小米蓝牙直连文档](https://iot.mi.com/v2/new/doc/plugin/other/connection-ble)

`main/tdq5` 的 MIoT 登录、加密和属性编码改编自 MIT 许可的 SmartLED 项目，原许可证随代码保留。参考项目的实测对象为灯具。[上游源码版本](https://github.com/kun4399/Smartled-esp32/tree/8351087798c21a80437a6e0abd59355f573c1ced)

## 板上 DeepSeek 语音对话

1. 把 DeepSeek 官方 API Key 以单行纯文本存为 TF 卡根目录的 `api_key.txt`（ASCII 或 UTF-8）。板子直接读取卡上的明文密钥，请妥善保管卡。已插卡且卡上还没有该文件时，也可以在 ESP-IDF 的 Python 环境中用 `python tools/provision_voice_key.py COM3` 从项目目录一次性写入。
2. 给板子供电，连好喇叭。在首页点 **Wi-Fi** 选择可上网的 2.4 GHz 热点，再点 **Back**。首次联网后板子通过 SNTP 校时，以验证 HTTPS 服务证书。重启后重新选择热点。
3. 打开 **DeepSeek 语音对话**，点 **开始说话** 后对麦克风提问，点 **发送** 上传。点 **取消** 可丢弃这次录音。单次最长 15 秒，录满会等待手动发送。语音对话在内存里处理，原首页的 **Save WAV** 仍用于保存手动录音。
4. 屏幕依次显示识别文本和回答，随后播放回答。可滚动查看文字，继续提问时会带上上一轮问答；点 **返回** 清空本次上下文。网络或账户出错时，屏幕会显示原因，可以再次提问。

ESP32 通过 HTTPS 将 16 kHz 单声道 WAV 送到官方语音识别接口，调用 `deepseek-flash`，再将合成的 24 kHz PCM 在板上转换为 16 kHz 播放。板上内置用于对话的 16 像素 GB2312 字库，由思源黑体生成，许可随 `main/voice_font.LICENSE.txt` 提供。[语音识别](https://api-docs.deepseek.com/zh-cn/api/asr/) · [模型对话](https://api-docs.deepseek.com/zh-cn/) · [语音合成](https://api-docs.deepseek.com/zh-cn/api/tts/)

原先考虑的局域网服务设计保存在[电脑中转语音方案](docs/电脑中转语音方案.md)。

## 官方资料

- [LCDwiki 板卡规格、原理图、IO 分配与资料包](https://www.lcdwiki.com/zh/3.5inch_ESP32-S3_Display)
- [乐鑫 ESP32-S3 蓝牙能力说明](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/ble/overview.html)
- [小智项目同板适配，含 320×480 面板初始化和触摸寄存器](https://github.com/78/xiaozhi-esp32/tree/main/main/boards/lcdwiki-es3c35p)
- [乐鑫 ST77922 驱动](https://components.espressif.com/components/espressif/esp_lcd_st77922)
- [ESP-IDF 构建、烧录与串口监视](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/start-project.html)
