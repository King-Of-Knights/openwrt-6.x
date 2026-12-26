# GL-AXT1800 on the Linux 6.12 NSS branch

Use this optional feed snapshot with a clean checkout. It keeps the board's
fan control package ahead of the generic package of the same name. It uses
Xray-core 26.12.22 and PassWall 26.12.26 from the PassWall feeds.

The current packages feed expects Rust support in the 6.18 build system.
For 6.12, take just Rust, bindgen and the SmartDNS 48.5 build recipe from
the last ImmortalWrt snapshot before that migration. The other packages
use the newer snapshot in `feeds.conf`.

Run these steps from the top of a fresh checkout with Bash and Git.

```bash
set -euo pipefail
test ! -e feeds.conf
cp nss-setup/gl-axt1800/feeds.conf feeds.conf
mkdir -p feeds/aurora_config_src feeds/rust_compat_src
fetch_snapshot() {
  local path="$1" url="$2" rev="$3"
  git init -q "$path"
  git -C "$path" remote add origin "$url"
  git -C "$path" fetch -q --depth=1 origin "$rev"
  git -C "$path" checkout -q --detach "$rev"
}
fetch_snapshot feeds/aurora_config_src/luci-theme-aurora https://github.com/eamonxg/luci-theme-aurora.git 1e0488f3e521e965a18e6ee7735085f01dd07019
fetch_snapshot feeds/aurora_config_src/luci-app-aurora-config https://github.com/eamonxg/luci-app-aurora-config.git a5299ce0144859f47683ec3bc40805bf616f534f
fetch_snapshot feeds/rust-legacy https://github.com/immortalwrt/packages.git 0f57d470941fd1742ca8fb24f0c1a54e539e9afb
git -C feeds/rust-legacy archive HEAD lang/rust devel/rust-bindgen net/smartdns | tar -x -C feeds/rust_compat_src
./scripts/feeds update -a
./scripts/apply-feed-patches.sh
./scripts/feeds install -a
```

Select the GL-AXT1800 IPQ60xx target, NSS 11.4, ath11k NSS support,
NSS-DP and ECM. Restore the desired build configuration before running
`make defconfig`. Keep private settings and generated images outside Git.
Check `bin/targets/qualcommax/ipq60xx/*.manifest` for the actual versions.
