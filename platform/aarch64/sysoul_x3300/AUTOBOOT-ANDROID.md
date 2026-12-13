# sysoul_x3300 上电自动完整启动（Android 14 + zone1 NPU）

适用：hvisor 三分区（zone0 root Linux / zone1 Linux NPU / zone2 Android 14），分支 `luanlai/haier`。

目标：烧录后**不接串口、不接外网**，上电直接进入 Android 桌面，NPU 推理服务（`192.168.255.3:8080`）可用，USB 键鼠可用。本文给构建/烧录侧，按 §4 的清单更新镜像；§1–§3 是实现说明。

基线提交：

| 提交 | 内容 |
| --- | --- |
| `2d595c8d` | 恢复 GKI split boot（vendor+init ramdisk、`force_normal_boot=1`） |
| `ed1e0970` | non-GKI zone2 单 boot ramdisk、PWM1 pinctrl、去 `force_normal_boot`（已由 `2d595c8d` 恢复） |
| `fe67377d` | zone2 DTS 增加 fake dclk / root clkset 注释 |
| `83ca954f` | zone1 bootargs 去掉 `earlycon`（保留 `console=hvc0`） |
| `c5fd7074` | zone0/sysoul_iron DTS 禁用 SD，UART5 选 m0 |

构建/部署脚本、SDK 板级文件和预编译输入清单在 `haier-program` 仓库：
`program/build/`、`program/sdk-patches/`、`program/inputs.md`。

---

## 0. 快速结论：镜像里必须有的 5 类东西

1. **启动链**：`hvisor.bin`、zone0/zone1/zone2/board DTB、root/zone kernel/ramdisk、`boot.scr`。
2. **rootfs 服务**：`hvisor-virtio`、`hvisor-zones`、`zone0-net`、`zone0-dhcp`、**`hvisor-dclk`**；以及 **`wait-virtio-ready.sh` 里的 pty reader**。
3. **fake dclk**：zone2 DTB 用 fake dclk；rootfs 带 `clkset`、`set-dclk.sh`、`hvisor-dclk.service`。
4. **Android**：WiFi/BT feature XML 修正、屏幕常亮/亮度/旋转默认值、misc BCB 清零。
5. **U-Boot / AMP**：SD 禁用 + UART5 m0 做进 U-Boot board DTS；amp 分区自动加载 RT-Thread（MCU M0）。

缺任何一项的表现：

- 缺 pty reader：guest console 输出背压，zone 启动变慢/卡住，Android 的 init 日志一多就更容易触发。
- 缺 fake dclk + clkset：VOP `set dclk_vop3 to 0`，DSI 带宽 ~40700，panel DCS -110，**黑屏**。
- 缺 Android XML 修正：system_server 的 WiFi/BT 初始化崩溃，可能反复重启触发 RescueParty。
- 缺 misc 清零：RescueParty 写的 BCB 会让下次启动进 recovery，提示 wipe data。

---

## 1. 启动链路与自动启动

### 1.1 依赖图

```
U-Boot (UART2 1.5M 控制台, AMP 已使能)
  └─ hvisor.bin + zone0.dtb + rk3588-sysoul_x3300.dtb
       └─ root Linux (zone0, 192.168.255.2)
            ├─ zone0-net.service        br0 + tap0/tap1 + eth0, 192.168.255.2/24
            ├─ zone0-dhcp.service       dnsmasq: zone1 .3, zone2 .4
            ├─ hvisor-virtio.service
            │    ExecStartPre : insmod /opt/hvisor/hvisor.ko
            │    ExecStart    : /opt/hvisor/hvisor virtio start configs/zones-npu-android.json
            │    ExecStartPost: /opt/hvisor/wait-virtio-ready.sh
            │         ├─ sleep 10（等 virtio 设备就绪）
            │         ├─ 启动 zone1/zone2 的 pty reader   ← §2
            │         └─ touch /run/hvisor-virtio.ready
            ├─ hvisor-dclk.service      After=hvisor-virtio, Before=hvisor-zones
            │    set-dclk.sh → clkset 17 62526316
            └─ hvisor-zones.service     After/Requires=hvisor-virtio
                 start-zones.sh → hvisor zone start zone1 / zone2
                      ├─ zone1 Linux NPU  (rkllm-web, 192.168.255.3:8080)
                      └─ zone2 Android 14 (DHCP 192.168.255.4)
```

顺序要点：

- `hvisor-virtio.service` 是 `Type=simple`、`Restart=always`；daemon 退出会自动重启。重启后 pty 会重新创建，**pty reader 必须在 `wait-virtio-ready.sh` 里启动**（每次启动都会执行），不能只放 `start-zones.sh`（oneshot，重启后不会重跑）。
- `hvisor-zones.service` 的 `start-zones.sh` 先等 `/run/hvisor-virtio.ready`（100 × 0.1s），再幂等地启动 zone1/zone2。`hvisor zone list` 里已有的 zone 不会被重复启动。
- `hvisor-dclk.service` 必须在 zone2 启动前把真实 dclk 设好，所以 `After=hvisor-virtio.service`、`Before=hvisor-zones.service`。
- `zone0-net.service` 在 `hvisor-virtio.service` 之前（`Before=`），`zone0-dhcp.service` 在 `zone0-net` 之后。

### 1.2 现有 unit 文件（deploy rootfs）

`/etc/systemd/system/hvisor-virtio.service`：

```ini
[Unit]
Description=hvisor virtio backend
After=network.target zone0-net.service
Wants=zone0-net.service

[Service]
Type=simple
WorkingDirectory=/opt/hvisor
ExecStartPre=/bin/sh -c 'grep -q "^hvisor " /proc/modules || insmod /opt/hvisor/hvisor.ko'
ExecStart=/opt/hvisor/hvisor virtio start /opt/hvisor/configs/zones-npu-android.json
# virtio start is asynchronous; block the unit start until the backend has
# had time to create the virtio devices, then expose a readiness marker.
ExecStartPost=/opt/hvisor/wait-virtio-ready.sh
# Remove the readiness marker when the backend stops/restarts.
ExecStopPost=/bin/rm -f /run/hvisor-virtio.ready
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
```

`/etc/systemd/system/hvisor-zones.service`：

```ini
[Unit]
Description=hvisor zones
After=hvisor-virtio.service
Requires=hvisor-virtio.service

[Service]
Type=oneshot
RemainAfterExit=yes
WorkingDirectory=/opt/hvisor
ExecStart=/opt/hvisor/start-zones.sh

[Install]
WantedBy=multi-user.target
```

`/opt/hvisor/start-zones.sh`：

```sh
#!/bin/sh
set -eu
i=0
while [ "$i" -lt 100 ] && [ ! -e /run/hvisor-virtio.ready ]; do
    /bin/sh -c 'sleep 0.1' 2>/dev/null || sleep 1
    i=$((i + 1))
done
[ -e /run/hvisor-virtio.ready ] || {
    echo "hvisor virtio backend is not ready" >&2
    exit 1
}

zones=$(/opt/hvisor/hvisor zone list 2>/dev/null || true)

case "$zones" in
    *zone1-npu*) ;;
    *) /opt/hvisor/hvisor zone start /opt/hvisor/configs/zone1-linux-npu.json ;;
esac

case "$zones" in
    *zone2-android*) ;;
    *) /opt/hvisor/hvisor zone start /opt/hvisor/configs/zone2-android.json ;;
esac
```

`wait-virtio-ready.sh` 现在是“删 marker → sleep 10 → touch marker”。**要按 §2.3 改成带 pty reader 的版本。**

### 1.3 新增 `hvisor-dclk.service`

```ini
[Unit]
Description=Set VOP dclk for zone2 display (62.5MHz workaround)
After=hvisor-virtio.service
Before=hvisor-zones.service

[Service]
Type=oneshot
ExecStart=/opt/hvisor/set-dclk.sh
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
```

```sh
systemctl enable hvisor-dclk.service
```

如果 `clkset` 重试较久，给 service 加 `TimeoutStartSec=180`，避免 systemd 默认 90s 超时杀掉脚本。

脚本与 `clkset` 见附录 A/B；原理见 §3.4。

### 1.4 使能检查

以下 unit 必须在 `/etc/systemd/system/multi-user.target.wants/` 有符号链接（`systemctl is-enabled` 为 `enabled`）：

```
hvisor-virtio.service
hvisor-zones.service
hvisor-dclk.service
zone0-net.service
zone0-dhcp.service
```

---

## 2. pty reader 逻辑

### 2.1 为什么需要

hvisor-tool 为每个 virtio-console 设备创建一对 pty，并在日志里打印：

```
char device redirected to /dev/pts/N
```

guest 的 console TX 通过 virtio queue 发给 tool，tool 再写到 pty。**如果 root 侧没有人读 pty 的 slave 端**，pty 缓冲区满后 tool 无法继续回收 TX buffer，guest 的 console 输出会被背压；zone 启动/Android init 大量打印时就会卡住或显著变慢。因此必须在 `hvisor zone start` 之前由 root 启动 reader。

### 2.2 pty 与 zone 的对应

组合配置 `configs/zones-npu-android.json` 里 zone1 在前、zone2 在后：

| zone | console mmio | irq | 实验室板上 pty |
| --- | --- | --- | --- |
| zone1 (NPU) | `0xff9e0000` | `0x42` | `/dev/pts/0` |
| zone2 (Android) | `0xffa30000` | `0x68` | `/dev/pts/1` |

tool 按 zone/device 创建顺序分配 pty，所以“最新一次启动的最后两条 redirect 行”就是 zone1、zone2。**不要在生产脚本里硬编码 `/dev/pts/0`、`/dev/pts/1`**（重启后编号可能变化）；用日志解析。

### 2.3 推荐 `wait-virtio-ready.sh`（含 readers）

```sh
#!/bin/sh
# hvisor-tool's `virtio start` runs as a daemon and initializes the virtio
# devices asynchronously.  Wait for the devices, start one reader per guest
# console, then expose the readiness marker consumed by start-zones.sh.
set -eu

rm -f /run/hvisor-virtio.ready
sleep 10

# The backend logs one "char device redirected to /dev/pts/N" line per
# virtio-console in zone/device order.  Dedupe repeated messages and take
# the last two: the newest daemon start creates zone1 then zone2.
ptys=$(journalctl -b -u hvisor-virtio --no-pager 2>/dev/null \
       | grep -oE '/dev/pts/[0-9]+' | awk '!seen[$0]++' | tail -2)
z1=$(echo "$ptys" | sed -n 1p)
z2=$(echo "$ptys" | sed -n 2p)

mkdir -p /var/log/hvisor
if [ -n "$z1" ]; then
    setsid cat "$z1" > /var/log/hvisor/zone1-console.log 2>&1 < /dev/null &
else
    echo "wait-virtio-ready: zone1 console pty not found" >&2
fi
if [ -n "$z2" ]; then
    setsid cat "$z2" > /var/log/hvisor/zone2-console.log 2>&1 < /dev/null &
else
    echo "wait-virtio-ready: zone2 console pty not found" >&2
fi

# Only now let start-zones.sh proceed: readers are already draining.
touch /run/hvisor-virtio.ready
```

要点：

- `setsid` 让 reader 脱离当前会话；`< /dev/null` 防止它继承 systemd 的 stdin；`&` 后台运行。
- daemon 重启时 `ExecStopPost` 会删 marker，`ExecStartPost` 重新执行本脚本；旧 pty 关闭后旧 `cat` 会因 EIO 退出，新 reader 打开新 pty。日志文件用 `>` 覆盖，每次重启重置。
- 如果日志格式变化导致解析不到 pty，脚本会打印 warning 并仍然 touch marker（不让整个服务失败）；此时先 `journalctl -u hvisor-virtio | grep redirected` 排查，必要时临时用 `pts/0`、`pts/1` 兜底。
- 发送命令到 guest：`printf 'command\n' > /dev/pts/N`（root）；reader 只负责读输出。

### 2.4 验证

```sh
journalctl -b -u hvisor-virtio --no-pager | grep 'redirected'
ls -l /dev/pts/
ps -ef | grep 'cat /dev/pts'
tail -n 50 /var/log/hvisor/zone1-console.log   # zone1 Linux 启动日志
tail -n 50 /var/log/hvisor/zone2-console.log   # Android init 日志
```

---

## 3. Android 相关设置

### 3.1 WiFi / BT feature XML（必须进镜像）

现象与根因：

- 镜像只声明了 `android.hardware.wifi.direct`，没有声明 `android.hardware.wifi`。system_server 的 `WifiP2pService` / `WifiInjector` 初始化时崩溃；`WifiDisplayAdapter` 又依赖 `wifi.direct`，所以两个 feature 都要有。
- 蓝牙硬件实际未接。BT native stack 在没有 HAL 时 `StackManager::StartUp` 直接 abort。

构建期修复（首选）：

1. 在 `/system/etc/permissions/android.hardware.wifi.direct.xml`（或 product/vendor 下对应文件）中同时声明：

   ```xml
   <permissions>
       <feature name='android.hardware.wifi' />
       <feature name='android.hardware.wifi.direct' />
   </permissions>
   ```

2. 把所有 `*bluetooth*.xml` 的 feature 声明删掉或清空（`/system`、`/vendor`、`/product`、`/odm` 的 `etc/permissions`），例如内容只保留：

   ```xml
   <permissions/>
   ```

3. 如果产品配置里还有 WiFi/BT HAL 的 init service，一并去掉（无硬件）。

运行期 workaround（镜像只读/已签名时）：

- bind 的源文件必须放在 `/data/local/tmp`（放 `/metadata` 会 `EINVAL`）。
- init 没有 `CAP_SYS_ADMIN`，必须 `su 0 mount -o bind`。
- `wifi-both.xml` bind 到 `/system/etc/permissions/android.hardware.wifi.direct.xml`；一个 0 字节文件（或 `<permissions/>`）bind 到所有 `*bluetooth*.xml`。
- 每次开机都要重新做；只有构建期修复才能真正做到“烧录完直接启动”。

板上调试脚本 `dbgdsi.sh` 的对应逻辑（`/metadata/dbgdsi.sh`，由 init 服务在开机后执行）：

```sh
[ -d /data/local/tmp ] || return 1
cat > /data/local/tmp/wifi-both.xml <<'EOF'
<permissions>
    <feature name='android.hardware.wifi' />
    <feature name='android.hardware.wifi.direct' />
</permissions>
EOF
: > /data/local/tmp/empty-feature.xml
su 0 mount -o bind /data/local/tmp/wifi-both.xml \
    /system/etc/permissions/android.hardware.wifi.direct.xml
for f in /system/etc/permissions/*bluetooth*.xml \
         /vendor/etc/permissions/*bluetooth*.xml \
         /product/etc/permissions/*bluetooth*.xml \
         /odm/etc/permissions/*bluetooth*.xml; do
    [ -f "$f" ] && su 0 mount -o bind /data/local/tmp/empty-feature.xml "$f"
done
```

### 3.2 屏幕常亮 / 防止 suspend

锁屏超时后 screen-off → suspend，会杀掉 console 并让调试脚本冻结。即使 dclk 已修好，演示/产线也需要常亮。

- 内核 wakelock（root）：

  ```sh
  echo dbgkeep > /sys/power/wake_lock
  # 释放：echo dbgkeep > /sys/power/wake_unlock
  ```

- Android settings（system_server 起来后）：

  ```sh
  settings put system screen_off_timeout 2147483647
  settings put secure sleep_timeout 2147483647
  settings put system screen_brightness_mode 0
  settings put system screen_brightness 255
  settings put system accelerometer_rotation 0
  settings put system user_rotation 3
  ```

- 不要依赖 `svc power stayon true`：当前镜像里会报 `app_process: libnativeloader.so not found`。用上面的 settings + wakelock。
- 构建期推荐：在 SettingsProvider 的 defaults overlay 里设 `def_screen_off_timeout`、`def_screen_brightness`、`def_accelerometer_rotation`、`def_user_rotation` 等默认值；或在 system 分区放一个开机 oneshot 服务执行上面的命令 + wakelock。settings 存在 `/data`，首次开机后持久。
- 本项目已实现：`device/rockchip/rk3588/sysoul_x3300/overlay/.../SettingsProvider/.../defaults.xml` +
  `vendor/bin/sysoul-wakelock.sh`（`init.sysoul.rc`，`late_start`），等效于上面的 settings + wakelock。
- 实验手段（可选）：`setprop ctl.stop suspend-service`、`setprop ctl.stop android.system.suspend-service`；生产建议用 wakelock + 常亮设置。

### 3.3 旋转 3

面板原生 1024×600；rotation 3（270°）后显示为 600×1024。

```sh
settings put system accelerometer_rotation 0
settings put system user_rotation 3
wm user-rotation lock 3        # 可选；wm 依赖 app_process，可能失败，settings 已足够
```

验证：`dumpsys display` 或截图应为 600×1024。设置存 `/data`；构建默认值同上。

### 3.4 显示 dclk / 黑屏（fake dclk）

fake dclk 现在已实际应用到本仓库 `platform/aarch64/sysoul_x3300/image/dts/zone2-android.dts`（文件头注释保留实现说明）；构建侧仍需保证 rootfs 里的 `hvisor-dclk.service` 可用：

1. **zone2 DTB 用 fake dclk**：
   - 增加 `dclk-parent`（fixed-clock，62,526,316 Hz = `0x3ba136c`）和 `dclk-fake`（fixed-factor，1:1）。
   - VOP `vop@fdd90000` 的 `dclk_vp0..3`（SCMI id 6..9）和 `dclk_src_vp0..2`（id 11..13）改成 `dclk-fake`。
   - 使能的 1024×600 panel 的 `timing0 clock-frequency` 从 `0x3dfd240`（65 MHz）改成 `0x3ba136c`（62,526,316 Hz）。
2. **rootfs 带 clkset + 服务**：
   - `/opt/hvisor/clkset`（静态 aarch64，源码见附录 A）。
   - `/opt/hvisor/set-dclk.sh`（附录 B）。
   - `/etc/systemd/system/hvisor-dclk.service`（§1.3，enabled）。
   - 启动顺序：hvisor-virtio → hvisor-dclk → hvisor-zones，保证 zone2 初始化显示前真实 dclk 已经是 62,526,316。

不做会看到：VOP `set dclk_vop3 to 0, get 198000000`，DSI bandwidth ~40700（正常 ~416846），panel DCS -110，黑屏。

长期修复（不在本次范围）：virtio-SCMI 返回真实 `CLOCK_DESCRIBE_RATES`（min/max/step），并实现 SCMI v3.2 parent clock（`SUPPORTS_PARENT_CLOCK` bit 28、`CLOCK_POSSIBLE_PARENTS_GET 0xC`、`CLOCK_PARENT_SET 0xD`、`CLOCK_PARENT_GET 0xE`、`CLOCK_GET_PERMISSIONS 0xF`、permission bit 30），guest 6.1 补 `clk-scmi` parent 回调；然后去掉 fake/clkset。

### 3.5 RescueParty / misc BCB

多次启动失败后 Android RescueParty 会往 misc 分区 BCB（sector 32768）写：

```
boot-recovery --prompt_and_wipe_data --reason=RescueParty
```

下次启动就会进 recovery 并提示 wipe data。处理：

- 烧录/首次启动前把 misc 分区清零（4 MiB 全 0；deploy 已有 `misc-zero-4M.img`）。
- 清 `/metadata/bootstat/persist.sys.boot.reason`。
- 先修好 §3.1/§3.4 再反复重启，避免再次触发。

### 3.6 其它保持项

- **vold / FBE**：保留，userdata 加密和 `/data` 正常。
- **console**：Android 的 console init 服务保留（hvc0 → pty），否则 zone2 console 没有输出。
- **USB**：zone2 DTB 直通 `usbdrd3_0` + USB2 PHY，USB3 SuperSpeed PHY 仍归 root。USB3.0 口的键鼠实测可用；烧录时 OTG 口接 loader，烧完拔掉。
- **网络**：zone0 `br0` 192.168.255.2/24 + dnsmasq；zone1 192.168.255.3（MAC `00:11:22:33:44:55`）；zone2 192.168.255.4（MAC `02:00:00:00:01:02`）。NPU 前端 `http://192.168.255.3:8080/`。没有外网/NAT，浏览器提示“无互联网”属正常。
- **时间**：zone 内没有 RTC/外部 NTP 时时间可能不准，不影响启动。

---

## 4. 构建 / 烧录清单

### 4.1 boot 分区

| 文件 | 要求 |
| --- | --- |
| `hvisor.bin` | 分支构建（不要用旧 deploy 的 hvisor.bin） |
| `zone0.dtb` | 本仓库 `c5fd7074` 之后构建；SD 禁用 |
| `sysoul_iron.dtb` | 同上；SD 禁用 |
| `rk3588-sysoul_x3300.dtb` | Linux kernel 板级 DTB；U-Boot 自己的 DTB 在 `uboot.img` 的 FIT 里（SD 禁用，见 §5） |
| `zone1-linux-npu.dtb` / `sysoul_x3300_zone1-linux-npu.dtb` | `83ca954f` 之后构建；无 `earlycon`（6652 bytes） |
| `zone2-android14.dtb` / `zone2-android.dtb` | **fake dclk 版本**（§3.4） |
| `Image` | zone0/zone1 kernel；保留 `clk_ignore_unused` |
| `zone1-initramfs.cpio.gz` | zone1 ramdisk |
| `zone2-android14-Image` | kernel-6.1 构建的 vendor GKI Image（带 virtio/SCMI 配置） |
| `zone2-android14-ramdisk` | `init_boot.img` 的 generic ramdisk |
| `zone2-android14-vendor-ramdisk` | `vendor_boot.img` 的 vendor ramdisk（first_stage_ramdisk/fstab + modules） |
| `boot.scr` | bootargs，不要覆盖 |
| `u-boot.bin` | 带 AMP CONFIG 的 U-Boot |

deploy 目录里 `hvisor_boot.ext4`、`Image/hvisor_boot.ext4`、`boot/hvisor_boot.ext4` 三份容易不一致；以 `Image/` 或 `boot/` 的最新内容为准，烧录前用 `debugfs` 核对。

### 4.2 rootfs（zone0）

- [ ] `/opt/hvisor/hvisor`：分支工具（实验室板上是 60623739 字节的 debug 构建；不要用 deploy 旧 5.6 MB 版本）
- [ ] `/opt/hvisor/hvisor.ko`：与 `hvisor.bin` 匹配
- [ ] `/opt/hvisor/configs/`：`zones-npu-android.json`、`zone1-linux-npu.json`、`zone2-android.json`
- [ ] `/opt/hvisor/zone1-linux-Image`、`sysoul_x3300_zone1-linux-npu.dtb`、`zone1-initramfs.cpio.gz`
- [ ] `/opt/hvisor/zone2-android14-Image`、`-ramdisk`、`-vendor-ramdisk`、**fake `zone2-android14.dtb`**
- [ ] `/opt/hvisor/clkset`（静态）
- [ ] `/opt/hvisor/set-dclk.sh`
- [ ] `/etc/systemd/system/hvisor-dclk.service` + enable 符号链接
- [ ] `wait-virtio-ready.sh`（含 pty readers，§2.3）
- [ ] `start-zones.sh`（幂等）
- [ ] `hvisor-virtio.service`、`hvisor-zones.service`、`zone0-net.service`、`zone0-dhcp.service` enabled
- [ ] `network/zone0-net.sh`、`zone1-net.sh`、`zone2-net.sh`
- [ ] root bootargs 保留 `clk_ignore_unused`；zone1 不要 `earlycon`

### 4.3 Android 镜像（GKI 基线）

zone2 使用 GKI split boot：

```text
boot.img        -> GKI kernel
init_boot.img   -> generic ramdisk
vendor_boot.img -> vendor ramdisk（first_stage_ramdisk/fstab + vendor modules）
```

当前构建出的 vendor Image 是：

```text
size 36,014,592 bytes
sha256 86c47c78db4adbbdbddb30b7518f83e32649a64a2d189a3e81eed491492de0c7
```

hvisor-tool 实际加载的是 kernel-6.1 构建出的 vendor Image（带
`CONFIG_VIRTIO_MMIO/BLK/NET/CONSOLE` 和 SCMI virtio），不是 boot.img 里的
prebuilt GKI kernel。`update-android-zone2.sh` 解包三个镜像，把 kernel 写成
`zone2-android14-Image`、init_boot ramdisk 写成 `zone2-android14-ramdisk`、
vendor_boot ramdisk 写成 `zone2-android14-vendor-ramdisk`；zone2 config 有两个
module（vendor 在 `0x5b000000`，init 紧随 vendor 的 512 字节对齐末尾），DTB 带
`androidboot.force_normal_boot=1`，init 会切换到 `/first_stage_ramdisk` 并使用
vendor ramdisk 里的 fstab。

注意：fake dclk/DTB、WiFi/BT feature XML、屏幕设置**不在 kernel 镜像里**，按
§3/§4.1 单独做；fake dclk 已写进本仓库 zone2 DTS，重新构建 zone2 DTB 后会随
`hvisor_boot` 一起更新。

GKI 与 DTB 的关系（容易混淆，构建侧务必对齐）：

- GKI 路径使用 vendor 提供的 DTB/DTBO；hvisor 给 zone2 加载的是
  `/opt/hvisor/zone2-android14.dtb`，由本仓库
  `platform/aarch64/sysoul_x3300/image/dts/zone2-android.dts` 编译，**不是**
  Android 构建产物里的那个 DTB。
- 该 DTB 的 `androidboot.boot_devices` 必须写 virtio-mmio 平台名
  `ffa70000.virtio_mmio,ffa90000.virtio_mmio`，不能写 `vda`。Android
  first-stage 只为 boot device 创建 `/dev/block/by-name/*`；写成 `vda` 会
  找不到 `/dev/block/by-name/super`，在读取 super 之前就
  `reboot --bootloader`。
- U-Boot 自己的控制 DTB 嵌在 `uboot.img` 的 FIT `fdt` 节点里；`out/boot/rk3588-sysoul_x3300.dtb`
  是 Linux kernel 板级 DTB，不是 U-Boot DTB，boot.scr 也不会加载它。SD 禁用 +
  UART5 m0 的改动做在 U-Boot board DTS（§5）。

Android userspace 检查清单：

- [x] `android.hardware.wifi.direct.xml` 同时包含 `android.hardware.wifi` + `android.hardware.wifi.direct`
- [x] 所有 `*bluetooth*.xml` 的 feature 清空/删除（`BOARD_BLUETOOTH_SUPPORT=false`，构建后检查）
- [x] 屏幕常亮/亮度/旋转默认值（SettingsProvider overlay）
- [x] 开机 wakelock（`vendor/bin/sysoul-wakelock.sh` + `init.sysoul.rc`）
- [x] 保留 vold、console、init_boot/vendor_boot ramdisk
- [x] misc 分区清零（RescueParty BCB）

### 4.4 烧录

- [ ] misc 4 MiB 全 0（或 `misc-zero-4M.img`）
- [ ] boot / rootfs / zone1_rootfs / zone2_android / zone2_data 按 deploy 脚本写入
- [ ] `update.img` 重新生成（deploy 里的是旧的）
- [ ] 所有 ext4 写完后 `sync`（曾出现 `hvisor-dclk.service` 变成 0 字节）
- [ ] 首次启动不接串口、不接网线

### 4.5 上电验证

1. 上电：U-Boot → hvisor → root → 服务自动启动。
2. `hvisor zone list` 应有 zone1-npu、zone2-android。
3. `/var/log/hvisor/zone1-console.log` 有 Linux 启动；`zone2-console.log` 有 Android init。
4. Android：亮屏、旋转 3、USB 键鼠；浏览器打开 `http://192.168.255.3:8080/`。
5. zone1：`curl http://192.168.255.3:8080/api/status` 正常；NPU 推理接口可用。
6. 断电重启一次，确认幂等（zone 不重复启动，pty reader 重新拉起）。

---

## 5. U-Boot / AMP / SD-UART5（构建侧必须同步）

SD 卡槽与 UART5 m0 复用：
- `uart5m0-xfer` 使用 bank4 pin 0x1c / 0x1d，mux 0x0a；正好是 SD 的 `sdmmc-cmd`（bank4 0x1c mux 0x01）和 `sdmmc-clk`（bank4 0x1d mux 0x01）。
- 必须禁用 SD 才能把这两根脚给 UART5。

U-Boot board DTS（`rk3588-sysoul_x3300.dts`，在 U-Boot 树里，不在本仓库；本项目的副本在 `haier-program/program/sdk-patches/linux61/u-boot/arch/arm/dts/`）：

- `mmc@fe2c0000`：`status = "disabled";`
- `serial@feb80000`：`pinctrl-0 = <&uart5m0_xfer>;`（m0，不是 m1）；status 按 AMP 需要（root/zone0 里保持 disabled）。
- root 侧 `zone0.dts` / `sysoul_iron.dts` 的 SD disabled 已在本仓库 `c5fd7074` 提交；U-Boot 树里的 board DTS 要同步，否则重建 U-Boot 会覆盖二进制补丁，UART5/SD 冲突复发。

AMP：

- U-Boot 带 AMP CONFIG，会自动加载 amp 分区（16 MiB @ `0x0010a000`，`amp.img` 为 Rockchip AMP FIT，load `0x07b00000`）。
- RT-Thread 跑 **MCU M0**，不占 A 核 zone；UART5 1,500,000 8N1 作为 RT-Thread msh，UART2 1.5M 是 U-Boot 控制台。
- 保留 amp 内存 `0x07b00000` 预留和 root `clk_ignore_unused`。

---

## 6. 已知问题 / 风险（不阻塞“能启动”）

- zone1 偶发 SMP 启动 sync hang；hvisor-tool 的 console queue-lock 提交已回退到 `7ed8295f`，但仍偶发，需要继续查。
- SCMI 协议缺口：`DESCRIBE_RATES` 返回假数据、parent/permissions/notifications/P2A 缺失；当前用 fake dclk 规避。
- USB3 SuperSpeed PHY 未直通（USB2 键鼠可用）；NAT/外网未配；WiFi/BT 无硬件。
- deploy 镜像与板上 live 状态有差异（旧工具、旧 DTB、无 clkset、Android runtime bind 不持久）；以 §4 清单为准。
- rootfs overlay 修改需要 `sync`；断电可能丢失。
- `update.img` 是旧的；flash 脚本会同时写 boot 和 zone0_rootfs，注意不要用旧镜像覆盖。

---

## 附录 A：`clkset.c`

```c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <errno.h>

struct hvisor_scmi_clock_args {
    __u32 subcmd;
    __u32 data_len;
    __u32 zone_id;
    union {
        __u32 clock_count;
        struct {
            __u32 clock_id;
            __u32 enabled;
            __u32 parent_id;
            char clock_name[64];
            __u32 is_valid;
        } clock_attr;
        struct {
            __u32 clock_id;
            __u32 rate_index;
            __u32 num_rates;
            __u32 remaining;
            __u64 rates[8];
        } clock_rates_info;
        struct {
            __u32 clock_id;
            __u64 rate;
        } clock_rate_info;
        struct {
            __u32 clock_id;
            __u32 flags;
            __u64 rate;
        } clock_rate_set_info;
        struct {
            __u32 clock_id;
            __u32 flags;
            __u32 config;
            __u32 extended_config_val;
        } clock_config_info;
        struct {
            __u32 clock_id;
            char name[64];
        } clock_name_info;
        __u8 data[0];
    } u;
};

#define HVISOR_SCMI_CLOCK_IOCTL _IOWR(1, 32, struct hvisor_scmi_clock_args)
#define HVISOR_SCMI_CLOCK_GET_ATTR 0x02
#define HVISOR_SCMI_CLOCK_RATE_GET 0x04
#define HVISOR_SCMI_CLOCK_RATE_SET 0x05

static int clk_ioctl(int fd, struct hvisor_scmi_clock_args *a) {
    return ioctl(fd, HVISOR_SCMI_CLOCK_IOCTL, a);
}

int main(int argc, char **argv) {
    unsigned id = argc > 1 ? strtoul(argv[1], NULL, 0) : 17;
    unsigned long long rate =
        argc > 2 ? strtoull(argv[2], NULL, 0) : 65000000ULL;
    int fd = open("/dev/hvisor", O_RDWR);
    struct hvisor_scmi_clock_args a;

    if (fd < 0) {
        perror("open /dev/hvisor");
        return 1;
    }

    memset(&a, 0, sizeof(a));
    a.subcmd = HVISOR_SCMI_CLOCK_GET_ATTR;
    a.zone_id = 2;
    a.u.clock_attr.clock_id = id;
    if (clk_ioctl(fd, &a) == 0)
        printf("attr id=%u valid=%u enabled=%u parent=%u name=%s\n", id,
               a.u.clock_attr.is_valid, a.u.clock_attr.enabled,
               a.u.clock_attr.parent_id, a.u.clock_attr.clock_name);
    else
        perror("get_attr");

    memset(&a, 0, sizeof(a));
    a.subcmd = HVISOR_SCMI_CLOCK_RATE_GET;
    a.zone_id = 2;
    a.u.clock_rate_info.clock_id = id;
    if (clk_ioctl(fd, &a) == 0)
        printf("rate_before id=%u rate=%llu\n", id,
               (unsigned long long)a.u.clock_rate_info.rate);
    else
        perror("get_rate");

    memset(&a, 0, sizeof(a));
    a.subcmd = HVISOR_SCMI_CLOCK_RATE_SET;
    a.zone_id = 2;
    a.u.clock_rate_set_info.clock_id = id;
    a.u.clock_rate_set_info.flags = 0;
    a.u.clock_rate_set_info.rate = rate;
    if (clk_ioctl(fd, &a) == 0)
        printf("set_rate id=%u rate=%llu ok\n", id, rate);
    else
        perror("set_rate");

    memset(&a, 0, sizeof(a));
    a.subcmd = HVISOR_SCMI_CLOCK_RATE_GET;
    a.zone_id = 2;
    a.u.clock_rate_info.clock_id = id;
    if (clk_ioctl(fd, &a) == 0)
        printf("rate_after id=%u rate=%llu\n", id,
               (unsigned long long)a.u.clock_rate_info.rate);
    else
        perror("get_rate2");

    close(fd);
    return 0;
}
```

编译（在 x86 主机交叉编译，或在板子上本地编译）：

```sh
aarch64-linux-gnu-gcc -static -O2 -o clkset clkset.c
# 或板子上：gcc -static -O2 -o clkset clkset.c
```

注意：struct 必须与当前 `hvisor.ko` 的 ioctl ABI 一致；换 hvisor 版本后要重新确认。

## 附录 B：`set-dclk.sh` 与 service

```sh
#!/bin/sh
# Retry until the root dclk_vop3 reaches 62,526,316 Hz (hvisor.ko clock
# provider may still be initializing when the unit starts).
mount -t debugfs none /sys/kernel/debug 2>/dev/null
for i in $(seq 1 120); do
    rate=$(cat /sys/kernel/debug/clk/dclk_vop3/clk_rate 2>/dev/null)
    [ "$rate" = "62526316" ] && exit 0
    /opt/hvisor/clkset 17 62526316 >/dev/null 2>&1
    sleep 1
done
exit 1
```

`/etc/systemd/system/hvisor-dclk.service` 见 §1.3；`systemctl enable hvisor-dclk.service`。

## 附录 C：Android 运行期脚本要点

板上 `/metadata/dbgdsi.sh` 是调试/验证脚本，由 init 服务在开机后执行，主要做：

1. `echo dbgkeep > /sys/power/wake_lock`；可选 `ctl.stop suspend-service`。
2. 等 `/data/local/tmp` 出现后，写 `wifi-both.xml` / `empty-feature.xml`，`su 0 mount -o bind` 到 §3.1 的目标文件；失败重试。
3. 轮询 `sys.boot_completed`，记录 `bootstatus`。
4. `settings put` 屏幕常亮/亮度/旋转（§3.2、§3.3）。
5. 自测：ping zone0/zone1、curl NPU 前端/`api/status`、`screencap`。

生产镜像优先把 1–4 的等效逻辑做进 system 分区（XML + SettingsProvider 默认值 + 开机服务），脚本只作为调试兜底。init 服务示例（按你们的 SELinux 策略调整）：

```
service hvisor-dbg /system/bin/sh /metadata/dbgdsi.sh
    class late_start
    user root
    group root system
    oneshot
    seclabel u:r:su:s0
```
