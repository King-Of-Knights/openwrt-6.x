# GL-AXT1800 with PPE and NSS Wi-Fi

This experimental board profile targets IPQ60xx and Linux 6.18.
The wired ports use qca_edma and qca_ppe. The SoC radios use ath11k
and nss-wifi-drv. The firmware package includes 12.5 and 11.4 and
starts with 12.5. The vendor NSS-DP and ECM packages belong to the
separate [daily build](https://github.com/King-Of-Knights/openwrt-6.x/tree/main/nss-setup/gl-axt1800).

The base is [Julius Bairaktaris's PPE/NSS tree](https://github.com/JuliusBairaktaris/openwrt-ppe-nss/tree/7344ffaeef565c050a9f7411b6b473d11db3e3bd).
That revision defaults to Linux 7.3. This branch uses the retained 6.18
target configuration and patches. Upstream testing focused on the AX3600.

## Build

Start at the root of a clean checkout of this branch with Bash and Git.
The feed list pins Xray-core 26.12.22 and PassWall 26.12.26. Installing
SmartDNS first keeps the recipe with its web interface. Node.js 24 builds
the File Browser frontend on the host.

```bash
set -euo pipefail
test ! -e feeds.conf
cp seeds/gl-axt1800/feeds.conf feeds.conf
mkdir -p feeds/aurora_config_src
fetch_snapshot() {
  local path="$1" url="$2" rev="$3"
  git init -q "$path"
  git -C "$path" remote add origin "$url"
  git -C "$path" fetch -q --depth=1 origin "$rev"
  git -C "$path" checkout -q --detach "$rev"
}
fetch_snapshot feeds/aurora_config_src/luci-theme-aurora https://github.com/eamonxg/luci-theme-aurora.git 1e0488f3e521e965a18e6ee7735085f01dd07019
fetch_snapshot feeds/aurora_config_src/luci-app-aurora-config https://github.com/eamonxg/luci-app-aurora-config.git a5299ce0144859f47683ec3bc40805bf616f534f
./scripts/feeds update -a
./scripts/apply-feed-patches.sh
./scripts/feeds install -p packages smartdns
./scripts/feeds install -a
test -e .config || cp seeds/gl-axt1800/config.seed .config
make defconfig
make download -j8
make -j"$(nproc)"
```

## Check a build

The seed contains package choices only. Keep personal configuration,
keys and generated images outside Git. Check the manifest in
`bin/targets/qualcommax/ipq60xx/` for `kmod-nss-wifi-drv`,
`nss-firmware-ipq60xx`, `kmod-nft-offload` and `kmod-ath11k-ahb`.
The vendor `kmod-qca-nss-dp` and `kmod-qca-nss-ecm` should be absent.

Save the configuration and a known working sysupgrade image off the
router first. Verify recovery access, the SHA256 digest and the device
check with `sysupgrade -T`. Retained firewall options can leave flow
offloading disabled. Check both options below after reboot.

```sh
uname -r
uci -q get firewall.@defaults[0].flow_offloading
uci -q get firewall.@defaults[0].flow_offloading_hw
uci -q get nss-wifi.general.offload
cat /sys/module/ath11k/parameters/nss_offload
logread -e nss-wifi
```

Generate traffic from an attached client to check forwarding counters.
A loaded driver alone cannot establish how much traffic was offloaded.
