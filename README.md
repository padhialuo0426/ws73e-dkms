# WS73E USB 驱动

`ws73e` 为 USB ID 为 `ffff:3733` 的 WS73E 模组提供蓝牙低功耗（BLE）和星闪低功耗（SLE）接口。每插入一块模组，驱动就注册一个蓝牙控制器 `hciX` 和一个星闪字符设备 `/dev/hwsleN`。拔出时只注销对应模组。两套编号独立分配，可以通过同一 USB 接口下的 sysfs 节点确认对应关系。

## 内核兼容性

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

## 安装 WS73E 固件

模块由本仓库的两个 C 文件编译。设备启动时需要 WS73 Linux SDK 1.10.113 中的三个固件文件。以下命令从安信可发布包校验并提取这三个文件，在仓库根目录运行：

```sh
(
    set -eu
    sdk=ws73_sdk_linux_WS73_1.10.113.tar.gz
    if [ ! -f "$sdk" ]; then
        curl -fL -o "$sdk" "https://aithinker-static.oss-cn-shenzhen.aliyuncs.com/docs/Public%20Document%20Center/NearLink/ai-ws1/Support/$sdk"
    fi
    echo "39431718b3ab77cc26ca553acca401b97f71b47ea7c3417ebed19899f979a6d1  $sdk" | sha256sum -c -
    tmp=$(mktemp -d)
    trap 'rm -rf -- "$tmp"' EXIT
    tar -xzf "$sdk" -C "$tmp" firmware/e/ws73.bin firmware/e/wifi_cali.bin firmware/e/btc_cali.bin
    sudo install -d /lib/firmware/ws73e
    sudo install -m644 "$tmp"/firmware/e/*.bin /lib/firmware/ws73e/
)
```

## 通过 DKMS 安装驱动

首次安装时，从已为目标内核准备好的仓库根目录执行：

```sh
version=1.10.113_6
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

## 硬件测试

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

本仓库的驱动和测试代码采用 [GNU GPL 2.0 only](LICENSE)。WS73 SDK 固件由上游单独提供，其许可条款由固件提供方规定。
