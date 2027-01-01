# CLAUDE.md - Linux Kernel for HelloTechno HT-PA20

HT-PA20 (Xilinx Zynq-7000, dual Cortex-A9, ARM 32-bit) 向けのカーネル。
Xilinx linux-xlnx の `xlnx_rebase_v6.18_LTS` (6.18.40) を起点に、HT-PA20 用の変更を載せ、
kernel.org stable を merge したもの (v6.18.66、続いて v6.18.67、v6.18.68、v6.18.70、v6.18.71)。

- branch: `local-v6.18_LTS-htpa20` (origin: `sugiokasystem/linux-xlnx`, upstream: `xilinx` remote)
- 前世代: `local-v6.1_LTS-htpa20` (ローカル変更は 6.1 tag `xlnx_rebase_v6.1_LTS_2023.2` より後の部分)

## ブランチ構成 (共通の幹 + 機種ブランチ)

```
xilinx/xlnx_rebase_v6.18_LTS
  └─ local-v6.18_LTS-common     stable の merge と、どの機種でも挙動が変わらないドライバ修正
       └─ local-v6.18_LTS-htpa20   このブランチ。common を merge して取り込む (rebase しない)
```

- `common` に入れるもの: stable の merge (下記)、機種に依らない修正 (`gpio-pca953x.c` の DT alias、
  `macb_main.c` の link-up 時 TSTART、`PL_DISP` の Kconfig select、`xlnx_formatter_pcm.c` の dev_dbg)。
  ほかの機種から移したもの (HT-PA20 では該当する経路を通らない): `gpio-xilinx.c` の DT alias、`macb_main.c` の
  共有 MDIO 対応、`micrel.c` の KSZ9131 LED、`i2c-xiic.c` の THDDAT。
  入れたら `git merge local-v6.18_LTS-common` でこのブランチに取り込む
- このブランチに置くもの: DTS、defconfig、トップ `Makefile` の既定値、`CLAUDE.md` / `memo.txt`、機種の方針に
  あたるドライバ変更 (`pwrseq_emmc.c`、`scsi_error.c`、`pwm_bl.c`)
- `git diff local-v6.18_LTS-common local-v6.18_LTS-htpa20` が HT-PA20 固有の変更の全部になる

## ビルド

トップの `Makefile` に `ARCH=arm` / `CROSS_COMPILE=arm-linux-gnueabihf-` / `LOADADDR=0x200000` /
`INSTALL_MOD_PATH=../rootfs` / `INSTALL_PATH=../rootfs/boot` を既定値として埋め込んであるので、引数は不要。

```bash
make hellotechno_htpa20_defconfig
make -j$(nproc) zImage dtbs modules
make modules_install            # -> ../rootfs/lib/modules
```

- defconfig: `arch/arm/configs/hellotechno_htpa20_defconfig` (変更後は `make savedefconfig` で正規化する)
- device tree: `arch/arm/boot/dts/xilinx/zynq-htpa20.dts` → `arch/arm/boot/dts/xilinx/zynq-htpa20.dtb`
  (6.1 では `arch/arm/boot/dts/` 直下だった)

## stable (CVE 修正) の取り込み

stable は `local-v6.18_LTS-common` に merge し、それをこのブランチに merge する (v6.18.68 までは、このブランチに
直接 merge していた。common の v6.18.68 merge はその解決結果と同じ内容にしてある)。
Xilinx のブランチは stable を merge で取り込んでいる (rebase ではない) ので、同じく `git merge v6.18.N` で上げる
(tag は `git fetch --no-tags https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git refs/tags/v6.18.N:refs/tags/v6.18.N`)。
conflict は Xilinx が手を入れたドライバに出る。conflict していない部分も自動 merge で壊れることがある
(v6.18.66 では `xlnx_formatter_pcm.c` の IRQ ハンドラの引数、`spi-zynq-qspi.c` の括弧) ので、conflict した
ファイルは merge 後の差分を Xilinx 版と見比べる。v6.18.67 の conflict は `drivers/usb/dwc3/dwc3-xilinx.c` だけだった
(下記の方針どおり Xilinx 版のまま)。v6.18.68 は conflict なし (Xilinx / HT-PA20 の変更と重なったのは
`Makefile`、`dwc3-am62.c`、`dwc3/host.c`、`virtio_ring.c`、`init/main.c`、`net/ipv4/af_inet.c` で、どれも stable の変更がそのまま入った)。

- v6.18.70 (common で merge) も conflict なし。ただし自動 merge で Xilinx 独自の `drivers/ufs/host/ufs-amd-versal2.c` が
  stable `ecfa1091155f` (`pwr_change_notify` の引数変更) と合わなくなるので、mainline `d3eba21c7170` の該当部分を入れた
- v6.18.71 (common で merge) は conflict なし。Xilinx / ローカルの変更と重なったのは `drivers/edac/versalnet_edac.c` と
  `drivers/gpu/drm/drm_edid.c` で、どちらも stable の変更がそのまま入った。dwc3 の変更は無い
- `drivers/usb/dwc3` は Xilinx の `xlnx_rebase_v6.18_LTS_2026.2_update` (`9689a252fde0`、v6.18.60 を merge したもの) と
  同じ内容にしておく (common の `7cc2c14ab22e`。`local-v6.18_LTS-edf` も同じ)。stable の merge で dwc3 に入る変更
  (v6.18.61 以降) は入れない: forceRM の変更などが Xilinx の hibernation 対応と噛み合わないので、Xilinx が update
  ブランチで解決したものに合わせる。stable を merge したら `git diff xilinx/<update ブランチ> -- drivers/usb/dwc3` が
  下記の 1 行だけであることを確認し、ほかに差があれば Xilinx 版に戻す。HT-PA20 では dwc3 はビルドされない (`CONFIG_USB_DWC3` 無効)
  - 例外: `host.c` の `props[7]` (stable v6.18.68 の `fdda89bac7f1`、common の `a88aa593c314`)。`dwc3_host_init()` は
    プロパティを最大 6 個入れるので、`props[6]` だと全部入ったとき (3.00a 以下のコアで DT に `snps,usb3_lpm_capable` と
    `snps,usb2-lpm-disable` の両方があるとき) に終端が無くなる。Xilinx の変更と絡まない 1 行なので入れてある。
    Xilinx の update ブランチが `props[7]` になったら、この例外は消える
- `spi-zynq-qspi.c` / `spi-cadence.c` も Xilinx 版のまま (stable の 4 バイトアドレス対応、16/32 bit 対応は入れていない)

## HT-PA20 固有の変更 (Xilinx tree との差分)

- DTS 一式、`arch/arm/boot/dts/xilinx/Makefile` への登録。aliases に `gpio906 = &gpio0` (sysfs GPIO base を
  6.1 と同じ 906 に固定。ユーザ空間が 906 + line 番号を使うため) と `mmc0`/`mmc1` (mmcblk 番号の固定) を入れてある
- `drivers/gpio/gpio-pca953x.c`: GPIO base を DT alias `gpioN` から取る (gpio-zynq.c と同じ方式)。DTS の
  `gpio890 = &tca6416` で TCA6416 (relay / extled) を 6.1 と同じ 890 に固定 (無いと 512 になる)
- `drivers/mmc/core/pwrseq_emmc.c`: Rev.E の eMMC 電源制御 (gpio0 109 = EMIO[55]、1 で eMMC の電源断。
  `mmc-pwrseq-emmc`) 用にパルス幅と待ち時間を延長。restart handler 側は atomic context なので `mdelay` を使う
- `drivers/scsi/scsi_error.c`: デバイスが offline になったら panic (再起動で復旧させる方針)
- `drivers/video/backlight/pwm_bl.c`: 既定の明るさを max の 3/4 に
- `sound/soc/xilinx/xlnx_formatter_pcm.c`: open 時のログを `dev_dbg` に
- `drivers/gpu/drm/xlnx/Kconfig`: `DRM_XLNX_PL_DISP` に `DRM_BRIDGE_CONNECTOR` の select を追加 (無いとリンクエラー)
- watchdog: DTS で `timeout-sec = <120>` と `reset-on-timeout`。defconfig で softlockup / hung task の panic を有効化
- `drivers/net/ethernet/cadence/macb_main.c`: リンク復帰時、送信リングに未送信フレームが残っていれば TSTART を書く。
  無いと、キューが BQL で止まった状態でリンクが切れた場合に、復帰後 TX watchdog (5 秒) が蹴るまで送信が止まる
  (Zynq-7000 の GEM は送信キューが 1 本なので、満杯なら毎回当たる。100Mbps 飽和で 4 回中 4 回、5〜6 秒)

6.1 にあった MMC のデバッグ用変更 (recovery 時の panic、エラー注入、`generic_cmd6_time` の無効化、
arasan の GPIO hw_reset) は 6.18 には移植していない。経緯と未解決の問題は `memo.txt` を参照。

## defconfig の注意 (6.1 → 6.18)

- `CONFIG_EMBEDDED` が廃止されたため `CONFIG_EXPERT=y` を明示している。これが無いと `DEBUG_KERNEL`、
  softlockup / hung task の panic、`GPIO_SYSFS` が落ちる
- `CONFIG_EXT3_FS` が廃止されたため `CONFIG_EXT4_FS=y` を明示している (無いと rootfs をマウントできない)
- iptables の legacy table は `CONFIG_NETFILTER_XTABLES_LEGACY` などが必要になった
- `CGROUP_NET_CLASSID` は 6.18 で xt_cgroup が select しなくなったので明示している
- MMC デバッグ用の `FAULT_INJECTION` / `FAIL_MMC_REQUEST` は外した
- `SECCOMP` は 6.1 では off だったが有効にした (既定値 y なので defconfig には現れない)。off だと chrony (`-F 1`) が起動に失敗する
- kernel version は `6.18.71-htpa20-YYYYMMDD` の形にする (git hash / `-dirty` / `+` を付けない)。6.1 の `.scmversion` は
  6.18 では効かないので、`CONFIG_LOCALVERSION_AUTO` を無効にし、トップの `Makefile` で `export LOCALVERSION =` (空) を定義している

## 作業ルール

- コーディングスタイルは Linux kernel の規約に従う。パッチは `scripts/checkpatch.pl` で確認する
- 実機 (HT-PA20) で動作確認してから commit する
