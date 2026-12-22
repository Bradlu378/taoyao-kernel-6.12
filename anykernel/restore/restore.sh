#!/sbin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Restore saved boot, vendor_boot, and dtbo partition images for Xiaomi 12 Lite (taoyao).

rz_out() {
  while [ $# -gt 0 ]; do
    printf 'ui_print %s\nui_print\n' "$1" >> "/proc/self/fd/$OUTFD";
    [ -n "$RLOG" ] && printf '%s\n' "$1" >> "$RLOG" 2>/dev/null;
    shift;
  done;
}

rz_fail_clean() {
  while [ $# -gt 0 ]; do
    rz_out "$1";
    shift;
  done;
  rz_out "Nothing was written." "Aborting...";
  rz_out "taoyao-result: restore-failed";
  exit 1;
}

rz_prop() {
  sed -n "s/^$1=//p" "$W/restore.prop" 2>/dev/null | tr -d '\r' | head -n 1;
}

rz_sum() {
  awk -v n="$1" '$2 == n || $2 == "*" n { print $1; exit }' "$W/SHA256SUMS" 2>/dev/null;
}

rz_find_part() {
  local name="$1" d p;
  if [ -n "${TY_DEV_ROOT:-}" ] && [ -e "$TY_DEV_ROOT/$name" ]; then
    readlink -f "$TY_DEV_ROOT/$name" 2>/dev/null || printf '%s' "$TY_DEV_ROOT/$name";
    return 0;
  fi;
  for d in /dev/block/bootdevice/by-name /dev/block/by-name; do
    if [ -e "$d/$name" ]; then
      readlink -f "$d/$name" 2>/dev/null || printf '%s' "$d/$name";
      return 0;
    fi;
  done;
  for p in /dev/block/platform/*/by-name/"$name" /dev/block/platform/*/*/by-name/"$name"; do
    if [ -e "$p" ]; then
      readlink -f "$p" 2>/dev/null || printf '%s' "$p";
      return 0;
    fi;
  done;
  return 1;
}

if [ ! -f "$RLOG" ] || ! grep -q '^taoyao-run: ' "$RLOG" 2>/dev/null; then
  printf 'taoyao-run: %s-%s\n' "$(date -u +%Y%m%d-%H%M%S 2>/dev/null || date +%Y%m%d-%H%M%S)" "$$" > "$RLOG" 2>/dev/null || true;
fi;

[ -s "$W/restore.prop" ] && [ -s "$W/SHA256SUMS" ] || \
  rz_fail_clean "!! Missing restore.prop or SHA256SUMS in restore zip.";

PROP_DEV=$(rz_prop device);
RSLOT=$(rz_prop slot);
SAVED_K=$(rz_prop kernel);
SAVED_RD=$(rz_prop boot_ramdisk);

case "$RSLOT" in
  _a|_b) ;;
  *) rz_fail_clean "!! Invalid slot '$RSLOT' in restore.prop.";;
esac;

rz_out "Taoyao 6.12 port: RESTORE slot $RSLOT";

if [ -z "${TY_TEST_DEVICE:-}" ] && [ -d /sys/fs/pstore ] && [ -n "$(ls -A /sys/fs/pstore 2>/dev/null)" ]; then
  if [ -d /tmp ] && [ -w /tmp ] && mkdir -p /tmp/taoyao-pstore 2>/dev/null && cp -rf /sys/fs/pstore/* /tmp/taoyao-pstore/ 2>/dev/null; then
    chmod 0755 /tmp/taoyao-pstore 2>/dev/null || true;
    chmod 0644 /tmp/taoyao-pstore/* 2>/dev/null || true;
    rz_out "- pstore logs of the last 6.12 boot saved to /tmp/taoyao-pstore (adb pull /tmp/taoyao-pstore)";
  fi;
  RSTAMP=$(date -u +%Y%m%d-%H%M%S 2>/dev/null || date +%Y%m%d-%H%M%S);
  for _ps in /sdcard /storage/emulated/0 /data/media/0 /sdcard1 /external_sd /usb_otg /usbstorage; do
    if [ -d "$_ps/taoyao-6.12-backup" ] && [ -w "$_ps/taoyao-6.12-backup" ]; then
      if mkdir -p "$_ps/taoyao-6.12-backup/pstore-restore-$RSTAMP" 2>/dev/null && \
         cp -rf /sys/fs/pstore/* "$_ps/taoyao-6.12-backup/pstore-restore-$RSTAMP/" 2>/dev/null; then
        chmod 0644 "$_ps/taoyao-6.12-backup/pstore-restore-$RSTAMP/"* 2>/dev/null || true;
        rz_out "- pstore logs persisted to $_ps/taoyao-6.12-backup/pstore-restore-$RSTAMP";
        break;
      fi;
    fi;
  done;
fi;

if [ "$PROP_DEV" != "taoyao" ]; then
  rz_fail_clean "!! This restore zip is for ${PROP_DEV:-unknown}, not this phone (taoyao).";
fi;

# Verify connected phone is taoyao (including OrangeFox/TWRP builds reporting ro.product.device=lahaina)
DEV_OK=0;
if [ -n "${TY_TEST_DEVICE:-}" ]; then
  case "$TY_TEST_DEVICE" in taoyao|taoyao_*|taoyaogl) DEV_OK=1;; esac;
  CUR_DEV="$TY_TEST_DEVICE";
else
  CUR_DEV="";
  if command -v getprop >/dev/null 2>&1; then
    for gp in ro.product.device ro.build.product ro.product.vendor.device ro.vendor.product.device \
              ro.product.odm.device ro.product.mod_device ro.boot.hwname \
              ro.boot.hardware.sku ro.boot.product.hardware.sku; do
      v=$(getprop "$gp" 2>/dev/null | tr -d '\r');
      [ -n "$CUR_DEV" ] || CUR_DEV="$v";
      case "$v" in taoyao|taoyao_*|taoyao*) DEV_OK=1;; esac;
    done;
    if [ "$DEV_OK" -eq 0 ]; then
      v=$(getprop ro.twrp.target.devices 2>/dev/null | tr -d '\r');
      printf '%s\n' "$v" | grep -qE '(^|,)taoyao($|_|,)' && DEV_OK=1;
    fi;
    if [ "$DEV_OK" -eq 0 ]; then
      for gp in orangefox.system.fingerprint ro.build.fingerprint ro.vendor.build.fingerprint; do
        v=$(getprop "$gp" 2>/dev/null | tr -d '\r');
        case "$v" in */taoyao/*|*/taoyao:*) DEV_OK=1; break;; esac;
      done;
    fi;
    if [ "$DEV_OK" -eq 0 ]; then
      for gp in ro.product.model ro.product.vendor.model ro.product.odm.model ro.product.bootimage.model; do
        v=$(getprop "$gp" 2>/dev/null | tr -d '\r');
        [ "$v" = "Xiaomi 12 Lite" ] && { DEV_OK=1; break; };
      done;
    fi;
  fi;
  for dtf in /proc/device-tree/model /sys/firmware/devicetree/base/model; do
    if [ "$DEV_OK" -eq 0 ] && [ -r "$dtf" ] && tr '\0' ' ' < "$dtf" 2>/dev/null | grep -qi 'taoyao'; then
      DEV_OK=1;
    fi;
  done;
  for clf in "${TY_PROC_BOOTCONFIG:-/proc/bootconfig}" "${TY_PROC_CMDLINE:-/proc/cmdline}"; do
    if [ "$DEV_OK" -eq 0 ] && [ -r "$clf" ] && grep -qiE 'taoyao|dsi_l9_42_02_0a_dsc_cmd' "$clf" 2>/dev/null; then
      DEV_OK=1;
    fi;
  done;
fi;
[ "$DEV_OK" -eq 1 ] || rz_fail_clean "!! This restore zip is for taoyao, not this phone (${CUR_DEV:-unknown}).";

# Verify bootloader is unlocked (warn only in booted Android where SuSFS/PlayIntegrity spoofs green/locked)
VBS=""; VDS=""; BOOT_DONE="";
BC_FILE="${TY_PROC_BOOTCONFIG:-/proc/bootconfig}";
CL_FILE="${TY_PROC_CMDLINE:-/proc/cmdline}";
if command -v getprop >/dev/null 2>&1 && [ -z "${TY_TEST_DEVICE:-}" ] && [ -z "${TY_PROC_BOOTCONFIG:-}" ] && [ -z "${TY_PROC_CMDLINE:-}" ]; then
  BOOT_DONE=$(getprop sys.boot_completed 2>/dev/null | tr -d '\r');
fi;
if [ -r "$BC_FILE" ]; then
  VBS=$(sed -n 's/^androidboot\.verifiedbootstate[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$BC_FILE" | head -n 1);
  VDS=$(sed -n 's/^androidboot\.vbmeta\.device_state[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$BC_FILE" | head -n 1);
fi;
if [ -r "$CL_FILE" ]; then
  for tok in $(cat "$CL_FILE" 2>/dev/null); do
    case "$tok" in
      androidboot.verifiedbootstate=*) [ -n "$VBS" ] || VBS="${tok#*=}";;
      androidboot.vbmeta.device_state=*) [ -n "$VDS" ] || VDS="${tok#*=}";;
    esac;
  done;
fi;
case "$VBS" in
  green|yellow|red)
    if [ "$BOOT_DONE" = "1" ]; then
      rz_out "! Note: Booted Android reports verifiedbootstate=$VBS (likely spoofed); proceeding.";
    else
      rz_fail_clean "!! The bootloader is LOCKED (verifiedbootstate=$VBS).";
    fi;
    ;;
esac;
case "$VDS" in
  locked)
    if [ "$BOOT_DONE" = "1" ]; then
      rz_out "! Note: Booted Android reports vbmeta.device_state=$VDS (likely spoofed); proceeding.";
    else
      rz_fail_clean "!! The bootloader is LOCKED (vbmeta.device_state=$VDS).";
    fi;
    ;;
esac;

DEV_BOOT=$(rz_find_part "boot${RSLOT}") || rz_fail_clean "!! Could not find boot${RSLOT}.";
DEV_VBOOT=$(rz_find_part "vendor_boot${RSLOT}") || rz_fail_clean "!! Could not find vendor_boot${RSLOT}.";
DEV_DTBO=$(rz_find_part "dtbo${RSLOT}") || rz_fail_clean "!! Could not find dtbo${RSLOT}.";

HB_WANT=$(rz_sum boot.img);
HV_WANT=$(rz_sum vendor_boot.img);
HD_WANT=$(rz_sum dtbo.img);
[ ${#HB_WANT} -eq 64 ] && [ ${#HV_WANT} -eq 64 ] && [ ${#HD_WANT} -eq 64 ] || \
  rz_fail_clean "!! The saved images do not match SHA256SUMS (incomplete SHA256SUMS).";

# Fast path: slot already holds the exact saved images
HB_NOW=$(sha256sum "$DEV_BOOT" 2>/dev/null | awk '{ print $1 }');
HV_NOW=$(sha256sum "$DEV_VBOOT" 2>/dev/null | awk '{ print $1 }');
HD_NOW=$(sha256sum "$DEV_DTBO" 2>/dev/null | awk '{ print $1 }');
if [ "$HB_NOW" = "$HB_WANT" ] && [ "$HV_NOW" = "$HV_WANT" ] && [ "$HD_NOW" = "$HD_WANT" ]; then
  rz_out "Slot $RSLOT already holds the saved images. Nothing to do.";
  rz_out "taoyao-result: restored";
  exit 0;
fi;

# Verify zip payload hashes BEFORE touching any partition by streaming each entry once
for p in boot.img vendor_boot.img dtbo.img; do
  case "$p" in
    boot.img) want="$HB_WANT"; exp_sz=$(rz_prop boot.size);;
    vendor_boot.img) want="$HV_WANT"; exp_sz=$(rz_prop vendor_boot.size);;
    dtbo.img) want="$HD_WANT"; exp_sz=$(rz_prop dtbo.size);;
  esac;
  got=$(unzip -p "$ZIPFILE" "$p" 2>/dev/null | sha256sum 2>/dev/null | awk '{ print $1 }');
  if [ "$got" != "$want" ]; then
    rz_fail_clean "!! The saved images do not match SHA256SUMS ($p mismatch).";
  fi;
  if [ -n "$exp_sz" ]; then
    psz=$(blockdev --getsize64 "$(eval echo \$DEV_$(echo "${p%.img}" | tr 'a-z' 'A-Z' | sed 's/VENDOR_BOOT/VBOOT/'))" 2>/dev/null || true);
    if [ -n "$psz" ] && [ "$exp_sz" -gt "$psz" ]; then
      rz_fail_clean "!! Saved $p ($exp_sz bytes) is larger than target partition ($psz bytes).";
    fi;
  fi;
done;

# Check if another ROM was installed on slot RSLOT since this backup (unless forced or boot is zeroed/unparseable)
FORCE_RZ=0;
for fd in /tmp /sdcard /storage/emulated/0 /data/media/0 /sdcard1 /external_sd /usb_otg /usbstorage; do
  [ -e "$fd/taoyao-force-restore" ] && FORCE_RZ=1;
done;
if [ -n "$SAVED_RD" ] && [ "$FORCE_RZ" -eq 0 ] && [ "$HB_NOW" != "$HB_WANT" ]; then
  if [ "$(head -c 4096 "$DEV_BOOT" 2>/dev/null | tr -d '\000' | wc -c | tr -d ' ')" != "0" ]; then
    mkdir -p "$W/chk";
    urc=0;
    (cd "$W/chk" && magiskboot unpack "$DEV_BOOT" >/dev/null 2>&1) || urc=$?;
    if [ "$urc" != "1" ] && [ -s "$W/chk/ramdisk.cpio" ]; then
      LIVE_RD=$(sha256sum "$W/chk/ramdisk.cpio" 2>/dev/null | awk '{ print $1 }');
      rm -rf "$W/chk";
      if [ -n "$LIVE_RD" ] && [ "$LIVE_RD" != "$SAVED_RD" ]; then
        rz_fail_clean "!! boot$RSLOT has another ramdisk than the saved boot.img (the ROM or Magisk changed after this backup)." \
          "!! Reflash the ROM instead, or flash the images via fastboot if intentional.";
      fi;
    else
      rm -rf "$W/chk";
    fi;
  fi;
fi;

# Stream and write vendor_boot -> boot -> dtbo with fsync, flushbufs, and full SHA-256 readback (with 1 retry)
rz_out "- Restoring saved images ($SAVED_K) to slot $RSLOT...";
for item in "vendor_boot.img:$DEV_VBOOT:$HV_WANT:vendor_boot$RSLOT" \
            "boot.img:$DEV_BOOT:$HB_WANT:boot$RSLOT" \
            "dtbo.img:$DEV_DTBO:$HD_WANT:dtbo$RSLOT"; do
  f="${item%%:*}"; rest="${item#*:}";
  dev="${rest%%:*}"; rest="${rest#*:}";
  want="${rest%%:*}"; lbl="${rest#*:}";
  blockdev --setrw "$dev" 2>/dev/null || true;
  ok_w=0;
  for try in 1 2; do
    if unzip -p "$ZIPFILE" "$f" 2>/dev/null | dd of="$dev" bs=1048576 conv=notrunc,fsync 2>/dev/null; then
      blockdev --flushbufs "$dev" 2>/dev/null || true;
      sync;
      got=$(sha256sum "$dev" 2>/dev/null | awk '{ print $1 }');
      if [ "$got" = "$want" ]; then
        ok_w=1;
        break;
      fi;
    fi;
  done;
  if [ "$ok_w" -ne 1 ]; then
    rz_out "!! Could not write: $lbl";
    rz_out "taoyao-result: restore-failed";
    exit 1;
  fi;
done;

rz_out "Slot $RSLOT holds the saved images again (sha256 read back): kernel $SAVED_K. Reboot.";
rz_out "taoyao-result: restored";
exit 0;
