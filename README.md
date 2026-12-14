# WS73E USB 驱动

本项目为 USB ID 为 `ffff:3733` 的 WS73E 模组提供蓝牙低功耗（BLE）和星闪低功耗（SLE）接口。Windows 应用通过 WinUSB 用户态库访问模组，Linux 使用 [DKMS 内核模块](#通过-dkms-安装驱动)。

## 在 Windows x64 上构建

在 Windows 10 x64 的 PowerShell 中进入仓库根目录，运行构建脚本。编译时无需管理员权限或连接模组。

```powershell
.\windows\build.cmd
Get-Item .\windows\Ws73eUsb.dll, .\windows\ws73e.exe
```

[构建脚本](windows/build.cmd) 调用 .NET Framework 4.x 的 64 位 C# 编译器。构建成功后，`windows` 目录中会生成用户态驱动库 `Ws73eUsb.dll` 和测试工具 `ws73e.exe`。

首次安装时，插入至少一根 WS73E，关闭正在使用它的程序。以管理员身份打开 **64 位 Windows PowerShell**，在仓库根目录运行以下命令。

```powershell
.\windows\install.ps1
.\windows\ws73e.exe list
```

安装脚本绑定微软签名的 WinUSB 驱动，加载 [仓库固件](firmware/ws73e/) 并执行自检。确认 `list` 显示的设备数与插入数量一致，且每根棒都显示 `runtime`。应用通过 DLL 选择设备，Windows 蓝牙设置无法直接选择这些模组。固件部署、双棒互通和压力测试见 [Windows 使用说明](windows/README.md)。

## 在 Linux 上构建和安装

每插入一块模组，Linux 驱动就注册一个蓝牙控制器 `hciX` 和一个星闪字符设备 `/dev/hwsleN`。拔出时只注销对应模组。两套编号独立分配，可以通过同一 USB 接口下的 sysfs 节点确认对应关系。

### 内核兼容性

| 已验证的平台 | 内核 | 源码准备 |
| --- | --- | --- |
| Arch Linux x86_64 | `7.3.6-arch1-1` | 直接构建 |
| 树莓派 4B，ARM64 | `6.18.50+rpt-rpi-v8` | 直接构建 |
| 香橙派 AI Pro，ARM64 | `5.10.0+` | 先应用旧内核补丁 |

在目标系统上安装 DKMS、编译工具和与目标内核匹配的头文件。Arch 使用 `linux` 内核时可执行 `sudo pacman -S --needed dkms base-devel linux-headers bluez-utils usbutils`。其他内核使用各自的头文件包。

仅在上表的 AI Pro 旧内核上，从干净的仓库根目录执行以下步骤，适配头文件及蓝牙 HCI 接口。其他厂商内核的适配情况取决于其回移补丁。

```sh
git apply --check patch/ws73e-linux-5.10.patch && git apply patch/ws73e-linux-5.10.patch
```

### 安装 WS73E 固件

本仓库随附 WS73 Linux SDK 1.10.113 中驱动需要的三个固件。克隆仓库后，可离线校验并安装。在仓库根目录执行以下命令，校验全部通过后才会安装：

```sh
(
    set -eu
    cd firmware/ws73e
    sha256sum -c SHA256SUMS
    sudo install -d /lib/firmware/ws73e
    sudo install -m644 ws73.bin wifi_cali.bin btc_cali.bin /lib/firmware/ws73e/
)
```

| 固件文件 | SHA-256 |
| --- | --- |
| [ws73.bin](firmware/ws73e/ws73.bin) | `7fe985457cffab011c49ecef2d5e973c63b5d0bde29eaeeeec54fb5be3e4a633` |
| [wifi_cali.bin](firmware/ws73e/wifi_cali.bin) | `c22a77c7323bea46ed8e6c10f105a3a4f3168a40888b3361324aeee3fcab73b4` |
| [btc_cali.bin](firmware/ws73e/btc_cali.bin) | `93a2d1a944a762c47ac11932f3dc32dc3cf77959cc5e0e2038cc97b027e8cb0c` |

#### 从上游下载并校验

也可从安信可下载同一版本的 SDK。从仓库根目录执行以下命令，先校验完整发布包，再用仓库的 [SHA256SUMS](firmware/ws73e/SHA256SUMS) 核对提取出的固件，最后安装：

```sh
(
    set -eu
    sums="$PWD/firmware/ws73e/SHA256SUMS"
    sdk=ws73_sdk_linux_WS73_1.10.113.tar.gz
    if [ ! -f "$sdk" ]; then
        curl -fL -o "$sdk" "https://aithinker-static.oss-cn-shenzhen.aliyuncs.com/docs/Public%20Document%20Center/NearLink/ai-ws1/Support/$sdk"
    fi
    echo "39431718b3ab77cc26ca553acca401b97f71b47ea7c3417ebed19899f979a6d1  $sdk" | sha256sum -c -
    tmp=$(mktemp -d)
    trap 'rm -rf -- "$tmp"' EXIT
    tar -xzf "$sdk" -C "$tmp" firmware/e/ws73.bin firmware/e/wifi_cali.bin firmware/e/btc_cali.bin
    (cd "$tmp/firmware/e" && sha256sum -c "$sums")
    sudo install -d /lib/firmware/ws73e
    sudo install -m644 "$tmp"/firmware/e/*.bin /lib/firmware/ws73e/
)
```

### 通过 DKMS 安装驱动

首次安装时，从已为目标内核准备好的仓库根目录执行：

```sh
version=1.10.113_9
sudo install -d "/usr/src/ws73e-$version"
sudo install -m644 Makefile build.sh dkms.conf ws73e.h ws73e-main.c ws73e-boot.c "/usr/src/ws73e-$version/"
sudo dkms add -m ws73e -v "$version"
sudo dkms install -m ws73e -v "$version" -k "$(uname -r)"
sudo modprobe ws73e
dkms status -m ws73e
```

启用了强制模块签名的内核需要信任 DKMS 使用的签名密钥。仅编译模块时，在仓库根目录执行 `make -C "/lib/modules/$(uname -r)/build" M="$PWD" modules`，输出文件为 `ws73e.ko`。

插入模组后，可用 `lsusb -d ffff:3733` 查看 USB 枚举，用 `bluetoothctl list` 查看蓝牙控制器。以下命令按 USB 接口列出对应的 BLE 和 SLE 设备名：

```sh
for iface in /sys/bus/usb/drivers/ws73e/*:1.0; do
    [ -d "$iface" ] || continue
    printf '%s\n' "${iface##*/}"
    ls -1 "$iface/bluetooth" "$iface/misc"
done
```

### 硬件测试

测试脚本位于 [test/](test/)。从仓库根目录执行：

| 设备条件 | 命令 | 检查内容 |
| --- | --- | --- |
| 至少两块 WS73E | `sudo bash test/test-dynamic.sh` | 识别每块的 HCI 和 SLE 接口，按相邻两块分组测试空口广播和扫描 |
| 四块 WS73E | `sudo bash test/test-ws73e-connected-matrix.sh` | 遍历六种配对，分别建立 BLE GATT 和星闪 SSAP 连接，校验双向应用数据 |
| 至少四块 WS73E | `sudo python3 -u test/test-dynamic-hotplug.py` | 按提示拔出并重新插入一块，检查设备节点、已打开的描述符以及其余模组的通信 |

四棒连接测试的成功标记为 `MATRIX_EXIT SSAP=0 GATT=0`。要保留日志，可把标准输出和错误输出一起写入本地 `logs/` 目录：

```sh
mkdir -p logs
sudo bash test/test-ws73e-connected-matrix.sh >"logs/matrix-$(date +%Y%m%d-%H%M%S).log" 2>&1
```

## 许可证

本仓库的驱动和测试代码采用 [GNU GPL 2.0 only](LICENSE)。随仓库分发的 WS73 SDK 固件适用固件提供方的许可条款。
