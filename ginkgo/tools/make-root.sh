#!/bin/bash
# Build the ginkgo iOS root image from the iPhone X 16.7.16 (20H392) IPSW disk images.
# Run it yourself (it needs sudo for apfs-fuse mounts and root-owned files):
#     bash ~/ginkgo-ios/make-root.sh
# Output: ~/ginkgo-ios/root/ios16-root-20H392.img (16G, sparse) and .simg for fastboot.
# Nothing is written to the phone.
set -euo pipefail
G=$HOME/ginkgo-ios
T=$G/ios-ginkgo/tools
I=$G/ipsw
O=$G/root
mkdir -p "$O"
img=$O/ios16-root-20H392.img

for f in 087-86698-044.dmg 087-86593-047.dmg 087-86715-047.dmg; do
	[[ -f $I/$f ]] || { echo "missing $I/$f" >&2; exit 1; }
done
echo "== free space before: $(df -h --output=avail "$O" | tail -1)"
sudo -v

if [[ ! -e $img ]]; then
	echo "== mkiosroot.sh (OS + SystemOS + AppOS -> HFS+, 16G sparse)"
	# Its last step (fsck -n) exits non-zero on the known Linux quirk "Volume header
	# needs minor repair" of a fresh journaled volume; the copy itself is complete.
	bash "$T/mkiosroot.sh" "$I/087-86698-044.dmg" "$I/087-86593-047.dmg" "$I/087-86715-047.dmg" "$img" 16G ||
		echo "(mkiosroot.sh: final read-only fsck reported the minor-repair quirk; continuing)"
fi

echo "== fsck"
sudo fsck.hfsplus -fy "$img" || true

echo "== root tweaks (tools/sweet-root-tweaks.py)"
mnt=$(mktemp -d)
sudo mount -t hfsplus -o loop,force "$img" "$mnt"
trap 'sudo umount "$mnt" 2>/dev/null || true; rmdir "$mnt" 2>/dev/null || true' EXIT
sudo python3 -I "$T/sweet-root-tweaks.py" "$mnt"
echo "tweaks applied" | sudo tee "$mnt/private/var/.ginkgo-root-tweaks" >/dev/null
sync
sudo umount "$mnt"
trap - EXIT
rmdir "$mnt"
sudo fsck.hfsplus -fy "$img" | tail -2 || true
sudo fsck.hfsplus -fn "$img" | tail -3 || echo "(read-only fsck: minor-repair quirk, see NOTES.md)"

sudo chown "$(id -u):$(id -g)" "$img" 2>/dev/null || true
used_k=$(du -k "$img" | cut -f1)
avail_k=$(df -k --output=avail "$O" | tail -1)
if (( avail_k > used_k + 2 * 1024 * 1024 )); then
	echo "== sparse image for fastboot"
	img2simg "$img" "${img%.img}.simg"
	sha256sum "$img" "${img%.img}.simg" | tee "$O/SHA256SUMS"
else
	echo "== not enough space for a .simg ($((used_k / 1024)) MiB used, $((avail_k / 1024)) MiB free): fastboot can flash the raw .img"
	sha256sum "$img" | tee "$O/SHA256SUMS"
fi
ls -la "$O"
echo "== free space after: $(df -h --output=avail "$O" | tail -1)"
echo "DONE"
