# WS73E Windows x64 用户态驱动

在 Windows 10 x64 19045 上测试过两块 USB ID 为 `FFFF:3733` 的 WS73E。微软签名的 WinUSB 负责 USB 传输，`Ws73eUsb.dll` 负责下载固件、处理 HCC 队列以及收发 SLE DLI 和 BLE HCI 帧。应用通过 DLL 选择并操作每根棒。

Windows 10 原生蓝牙栈支持一个本地控制器，微软的硬件指南要求本地控制器同时支持 BR 和 LE。两根受测 WS73E 的 HCI Read Local Supported Features（`0x1003`）均返回 `00 00 00 00 60 00 00 00`，即仅支持 LE。因此本实现通过 WinUSB 使用 BLE 和星闪，系统蓝牙设置和 WinRT Bluetooth API 无法直接选择这两根棒。[微软蓝牙 FAQ](https://learn.microsoft.com/en-us/windows-hardware/drivers/bluetooth/bluetooth-faq) · [Windows 10 蓝牙硬件要求](https://learn.microsoft.com/en-us/windows-hardware/design/component-guidelines/bluetooth#hardware)

## 从源码构建

以下命令都在仓库的 `windows` 目录中执行。构建只需要 64 位 Windows 和 .NET Framework 4.x 自带的 C# 编译器。用普通权限打开 Windows PowerShell，检查编译器路径并运行 [build.cmd](build.cmd)。

```powershell
Test-Path "$env:SystemRoot\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
.\build.cmd
if ($LASTEXITCODE -ne 0) { throw "WS73E build failed" }
Get-Item .\Ws73eUsb.dll, .\ws73e.exe
```

`Test-Path` 应返回 `True`。若返回 `False`，请检查 64 位 .NET Framework 4.x 安装。脚本先编译 `Ws73eUsb.dll`，再引用该库生成 `ws73e.exe`。两个文件均为 x64，运行时放在同一目录。

如果保留仓库目录结构，程序从 [../firmware/ws73e/](../firmware/ws73e/) 加载固件。单独部署时，将 `ws73.bin`、`wifi_cali.bin`、`btc_cali.bin` 一起复制到 EXE 所在目录。首次安装还要带上同目录的 [install.ps1](install.ps1) 和 [Bind.cs](Bind.cs)。

## 安装和验证

插入至少一根 WS73E，以管理员身份打开 **64 位 Windows PowerShell**，进入仓库的 `windows` 目录。若 VMware 询问 USB 归属，ROM 和固件启动后的设备都要连接到 Windows 主机。

```powershell
.\install.ps1
.\ws73e.exe list
```

确认每根棒都显示 `runtime`。若显示 `WS73E count: 0`，请检查设备是否已插入并由 Windows 主机接管。

安装脚本仅为当前已连接、没有驱动且匹配 WS73E 标识和接口的设备选择系统的 `winusb.inf`。它随后调用 `boot` 并等待设备重新枚举，必要时给运行态设备绑定 WinUSB，最后执行 `probe`。此过程会复位两种无线控制器，先退出使用这些棒的其他程序。若启动时 USB 被虚拟机接管，释放设备后重新执行安装脚本。

固件装入 RAM。已绑定驱动的设备断电重插后，`probe`、`pair` 或 `Dongle.Open` 会根据端点数量决定是否重新下载。换到新端口后如果设备管理器报告代码 28，重新运行安装脚本。要解除绑定，在设备管理器中对相应的 WS73E 选择“卸载设备”，保留系统的 WinUSB 驱动包。

| 命令 | 用途 |
| --- | --- |
| `list` | 枚举设备并报告 ROM 或运行态。编号按当前设备路径排序，重新插拔后可能变化 |
| `boot` | 验证固件 SHA-256，向 ROM 设备下载并等待运行态接口 |
| `probe` | 检查每块棒的 SLE 和 BLE 控制器，显示 HCI 报告的 LE 与 BR/EDR 能力 |
| `pair [服务端编号 客户端编号]` | 依次运行星闪和 BLE 双棒建链、写入和读取测试，默认用 0 和 1 |
| `sle` 或 `ble` | 只测试指定协议，编号参数同上 |
| `coex [--ble-first] [服务端编号 客户端编号]` | 默认先建立星闪连接。加 `--ble-first` 先建立 BLE 连接。两条连接保持期间交替校验双向数据 |

接入两根棒且 `list` 显示编号 0 和 1 后，运行以下命令，交换客户端和服务端角色。每次应看到 `SLE SSAP PASS` 和 `BLE GATT PASS`。

```powershell
.\ws73e.exe pair 0 1
.\ws73e.exe pair 1 0
```

`pair` 使用未加密的测试连接。SLE 交换 SSAP 信息、写入和读回两个独立的 16 字节随机值。BLE 使用临时静态随机地址，通过 ATT 进行 GATT 服务及特征发现，双向各校验 18 字节。测试完成后复位并关闭控制器。命令成功返回 0。

## 双协议共存

在同一对棒上测试两种建链顺序和两个角色方向。第一列编号为服务端，第二列为客户端。

```powershell
.\ws73e.exe coex 0 1
.\ws73e.exe coex 1 0
.\ws73e.exe coex --ble-first 0 1
.\ws73e.exe coex --ble-first 1 0
```

每次先在第一条链路上执行双向读写。保持这条连接并建立第二条链路，交替完成三轮 SSAP 和 GATT 双向读写，每次都逐字节比较随机载荷。关闭第二条链路后，再次通过第一条原有连接读写。成功标记为 `COEX PASS`。

BLE 先连接时，测试程序在 DLI `0x0C02` 中把星闪广播间隔的最小值和最大值都设为 211 个 125 µs 时隙（26.375 ms）。本机实测 BLE 连接间隔为 50 ms。旧广播间隔为 25 ms，容易反复落在 BLE 周期的相同位置。调整后广播时机随周期移动。直接通过 DLL 发送 DLI 的应用需自行设置该参数。星闪先连接和单独星闪测试沿用 200 个时隙。

在 Windows 10 19045 上使用两根 WS73E 实测，上述四条命令各运行 10 次，共 40 次全部通过。每次建链等待上限仍为 12 秒，测试程序不自动重连。

## 双协议持续压力测试

在两根棒上保持相同的服务端和客户端，用下列命令分别持续发送 900 秒。程序会先完成服务发现和连接检查。将 `900` 替换成 1 至 86400 之间的整数即可调整时长。

```powershell
.\ws73e.exe stress --ble-first 900 0 1
.\ws73e.exe stress 900 0 1
```

每块棒由一个工作线程独占。两个线程同时收发，四个方向各自维护序号和发送窗口，默认窗口为 3 包。客户端向服务端发送 Write Command，反向发送 Notification。可在秒数前加 `--window 6` 复测更高负载，支持 1 至 6 包。每个应用值长 16 字节，含 4 字节序号和 12 字节本轮该方向的随机标记。接收端校验连接句柄、协议字段、长度、序号和标记。窗口满时继续处理 USB 输入和另一协议的发送。若窗口持续满 5 秒，程序报告控制器流控超时并终止本轮。整个测试不做应用层重发或自动重连。

- `SAMPLE` 每 30 秒输出一次累计计数。短时测试按测试时长采样。C2S 表示客户端到服务端，S2C 表示服务端到客户端。采样时仍有在途包。
- `FINAL` 在停止提交后再接收 3 秒。每行依次记录阶段、已用毫秒、方向、发送数、有效去重接收数、异常包数、重复数、乱序补回数和最长有效接收间隔（毫秒）。
- `USB` 按设备报告运行态接收次数、异常 HCC 帧和待分发队列峰值。`ACL` 按协议和方向报告控制器容量、在途峰值、提交数、完成数、未完成数、溢出事件和多余完成计数。ACL 计数包含建链后的服务发现与压力测试前的检查数据，`FINAL` 仅统计压力测试载荷。
- `RESULT` 列出最终未交付数、应用层丢包百分比和有效吞吐量。吞吐量按有效去重接收数乘以 128 位、除以发送时长计算，包含测试序号。空口重传数及射频误包率需要独立测量。
- 关闭后建的链路后，程序会再检查先建的连接。若数据丢失、内容异常、出现重复或连接失败，命令返回非零。异常退出时的 `FINAL` 可能包含尚未排空的在途包。

### 控制器和 USB 流控

`GetAclFlow(true)` 从星闪 DLI `0x0402` 读取 ACB 缓冲区信息，`GetAclFlow(false)` 从 BLE HCI `0x2002` 读取 LE ACL 缓冲区信息。两根实测棒每个协议均报告 6 个发送缓冲位。每次 USB 提交成功后占用一位。星闪 `0x0009` 和 BLE `0x13` 完成事件按连接句柄归还对应数量。接收端的应用序号只用于核对交付。压力测试以配置窗口和控制器容量中的较小值限制在途数。

每个设备独立复用 20 KiB USB 接收缓冲区和小包发送缓冲区。DLL 在 HCC 解包时记账，应用从队列取走同一事件时不会重复归还额度。持续双协议收发时，先检查 `InFlight < Capacity` 再提交，并定期用 `Pump` 取出两个协议的事件和数据。同步写入遇到额度耗尽时会继续读取 USB，约 3 秒未获得额度则超时。每个设备的调用方应串行操作并处理好两个协议的回调。

## 应用接口

在 x64 .NET Framework 项目引用 `Ws73eUsb.dll`。每个设备路径由一个同步调用方独占，两个控制器共用该设备的 USB 接收队列。以下示例只检查地址返回长度。

```csharp
using (var device = WS73E.Dongle.Open(WS73E.Dongle.Paths()[0], firmwareDirectory))
{
    device.Radio(true, true); // SLE, enable
    try
    {
        byte[] address = device.Dli(0x0406, new byte[0]);
        Console.WriteLine(address.Length);
    }
    finally
    {
        try { device.Dli(0x0408, new byte[0]); }
        finally { device.Radio(true, false); }
    }
}
```

`Radio(false, true)` 打开 BLE。控制命令使用 `Dli` 或 `Hci`，裸帧使用 `WriteDli`、`ReadDli`、`WriteHci`、`ReadHci`。读操作接收帧匹配谓词和毫秒超时，未匹配的帧在队列中暂存。连接建立等异步操作需继续等待对应事件。应用收到拔出错误后应释放原对象并重新枚举。具体报文见 [PairTest.cs](PairTest.cs)。
