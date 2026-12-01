#!/bin/bash
# Build a ginkgo XNU boot image with the host's current UTC time stamped in
# (boot-arg ginkgo_epoch) and RAM-boot it at once. Nothing is flashed.
# usage: boot-now.sh RUN TAG "extra boot-args"
set -euo pipefail
R=$1; TAG=$2; EXTRA=${3:-}
cd ~/ginkgo-ios
O=boot/run$R-$TAG; rm -rf "$O"; mkdir -p "$O"
python3 -I ios-ginkgo/tools/mkadt.py "$O/ginkgo.adt" --board ginkgo --touch-fw touch-fw/novatek_ts_tianma_fw.bin >/dev/null
ARGS="debug=0xc serial=3 cpus=8 keepsyms=1 -noprogress rd=emmcroot0 emmcrw=1 rootrw=1 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 wdt=-1 sweetfb_hz=30 sweetfb_keepon=1 $EXTRA ginkgo_epoch=$(date -u +%s)"
python3 -I ios-ginkgo/tools/mkpayload.py kernel/run$R/kernel.development.ginkgo "$O/ginkgo.adt" "$O/payload.bin" --cmdline "$ARGS" >/dev/null
(cd shim-ginkgo && ./build.sh "../$O/payload.bin" >/dev/null 2>&1)
cp shim-ginkgo/out/shim-boot.img "$O/xnu-boot.img"
(cd "$O" && sha256sum xnu-boot.img payload.bin > SHA256SUMS && echo "$ARGS" > bootargs.txt)
echo "args: $ARGS"
timeout 60 fastboot -s 541ce25 boot "$O/xnu-boot.img" 2>&1 | tail -1
date +%T
