# SPDX-License-Identifier: GPL-2.0-only
#
# Xiaomi 12 Lite (taoyao) Linux 6.12 Transactional Installer Library
# Sourced by anykernel.sh after tools/ak3-core.sh.

TY_BACKUPNAME=taoyao-6.12-backup;
TY_STORES="/sdcard /storage/emulated/0 /data/media/0 /sdcard1 /external_sd /usb_otg /usbstorage";
TY_LASTLOG="";
TY_MIN_TMP_MB=${TY_MIN_TMP_MB:-600};
TY_MIN_STORE_MB=${TY_MIN_STORE_MB:-500};

TY_BDIR="";
TY_INSTLOG="";
TY_ALTLOG="";
TY_STAMP="";
TY_RUN="";
TY_KREL="";
TY_BOOT_RD_SHA="";
TY_IPA_STOCK="-1";
TY_IPA_REASON="auto: ROM not recognised";
TY_AUDIO_STOCK="-1";
TY_AUDIO_REASON="auto: ROM not recognised";
TY_RD_KIND="unknown";
TY_IS_HYBRID_RD=0;
TY_DISPFEAT="keep";
TY_ROM_STATE="unknown";
TY_ROM_LABEL="";
TY_ROM_FPR="";
TY_ROM_UTC="";
TY_ROM_DATE="";
TY_ROM_INC="";
TY_ROM_VER="";
TY_ROM_FROM="";

ty_log_raw() {
  [ -n "$AKHOME" ] && printf '%s\n' "$1" >> "$AKHOME/install.log" 2>/dev/null;
  [ -n "$TY_LASTLOG" ] && printf '%s\n' "$1" >> "$TY_LASTLOG" 2>/dev/null;
  [ -n "$TY_ALTLOG" ] && printf '%s\n' "$1" >> "$TY_ALTLOG" 2>/dev/null;
  [ -n "$TY_INSTLOG" ] && printf '%s\n' "$1" >> "$TY_INSTLOG" 2>/dev/null;
  return 0;
}

ty_print() {
  while [ $# -gt 0 ]; do
    ui_print "$1";
    ty_log_raw "$1";
    shift;
  done;
}

ty_meta() {
  ty_log_raw "$1";
  ui_print "$1";
}

ty_sync_bdir_log() {
  if [ -n "$TY_BDIR" ] && [ -d "$TY_BDIR" ] && [ -f "$AKHOME/install.log" ]; then
    TY_INSTLOG="$TY_BDIR/install-$TY_STAMP.log";
    cp -f "$AKHOME/install.log" "$TY_INSTLOG" 2>/dev/null || true;
  fi;
}

ty_cleanup() {
  local m;
  for m in "$AKHOME"/stage/mnt_*; do
    [ -d "$m" ] || continue;
    umount "$m" 2>/dev/null || umount -l "$m" 2>/dev/null || true;
    rmdir "$m" 2>/dev/null || true;
  done;
  rm -rf "$AKHOME/stage" 2>/dev/null || true;
}

ty_abort_clean() {
  while [ $# -gt 0 ]; do
    ty_print "$1";
    shift;
  done;
  ty_print "Nothing was written." "Aborting...";
  ty_meta "taoyao-result: abort-clean";
  ty_sync_bdir_log;
  ty_cleanup;
  exit 1;
}

ty_free_mb() {
  df -Pk "$1" 2>/dev/null | awk 'NR == 2 { print int($4 / 1024) }';
}

ty_sha256() {
  sha256sum "$1" 2>/dev/null | awk '{ print $1 }';
}

ty_fsize() {
  wc -c < "$1" 2>/dev/null | tr -d ' ';
}

ty_part_size() {
  local dev="$1" sz="";
  sz=$(blockdev --getsize64 "$dev" 2>/dev/null || true);
  if [ -z "$sz" ] && [ -f "$dev" ]; then
    sz=$(ty_fsize "$dev");
  fi;
  printf '%s' "$sz";
}

ty_find_part() {
  local base="$1" sfx="${2:-$SLOT}" p d cand;
  for cand in "${base}${sfx}" "$base"; do
    [ -n "$cand" ] || continue;
    if [ -n "${TY_DEV_ROOT:-}" ] && [ -e "$TY_DEV_ROOT/$cand" ]; then
      readlink -f "$TY_DEV_ROOT/$cand" 2>/dev/null || printf '%s' "$TY_DEV_ROOT/$cand";
      return 0;
    fi;
    for d in /dev/block/bootdevice/by-name /dev/block/by-name /dev/block/mapper; do
      if [ -e "$d/$cand" ]; then
        readlink -f "$d/$cand" 2>/dev/null || printf '%s' "$d/$cand";
        return 0;
      fi;
    done;
    for p in /dev/block/platform/*/by-name/"$cand" /dev/block/platform/*/*/by-name/"$cand"; do
      if [ -e "$p" ]; then
        readlink -f "$p" 2>/dev/null || printf '%s' "$p";
        return 0;
      fi;
    done;
  done;
  return 1;
}

ty_init() {
  TY_STAMP=$(date -u +%Y%m%d-%H%M%S 2>/dev/null || date +%Y%m%d-%H%M%S);
  TY_RUN="${TY_STAMP}-$$";
  : > "$AKHOME/install.log";
  case "$AKHOME" in
    */ak)
      TY_ALTLOG="${AKHOME%/ak}/taoyao-6.12-last.log";
      : > "$TY_ALTLOG" 2>/dev/null || TY_ALTLOG="";
      ;;
  esac;
  TY_LASTLOG="";
  for _ld in /tmp /dev/tmp /data/local/tmp; do
    if [ -d "$_ld" ] && [ -w "$_ld" ]; then
      TY_LASTLOG="$_ld/taoyao-6.12-last.log";
      : > "$TY_LASTLOG" 2>/dev/null && break;
      TY_LASTLOG="";
    fi;
  done;
  ty_meta "taoyao-run: $TY_RUN";
  ty_print "============================================";
  ty_print "  Xiaomi 12 Lite (taoyao) - Linux 6.12";
  ty_print "============================================";
}

ty_check_device() {
  local dev_ok=0 cur_dev="" gp v dtf clf;
  if [ -n "${TY_TEST_DEVICE:-}" ]; then
    case "$TY_TEST_DEVICE" in taoyao|taoyao_*|taoyaogl) dev_ok=1;; esac;
    cur_dev="$TY_TEST_DEVICE";
  elif [ -n "${TY_TEST_MODE:-}" ]; then
    return 0;
  else
    if command -v getprop >/dev/null 2>&1; then
      for gp in ro.product.device ro.build.product ro.product.vendor.device ro.vendor.product.device \
                ro.product.odm.device ro.product.mod_device ro.boot.hwname \
                ro.boot.hardware.sku ro.boot.product.hardware.sku; do
        v=$(getprop "$gp" 2>/dev/null | tr -d '\r');
        [ -n "$cur_dev" ] || cur_dev="$v";
        case "$v" in taoyao|taoyao_*|taoyao*) dev_ok=1; break;; esac;
      done;
      if [ "$dev_ok" -eq 0 ]; then
        v=$(getprop ro.twrp.target.devices 2>/dev/null | tr -d '\r');
        printf '%s\n' "$v" | grep -qE '(^|,)taoyao($|_|,)' && dev_ok=1;
      fi;
      if [ "$dev_ok" -eq 0 ]; then
        for gp in orangefox.system.fingerprint ro.build.fingerprint ro.vendor.build.fingerprint; do
          v=$(getprop "$gp" 2>/dev/null | tr -d '\r');
          case "$v" in */taoyao/*|*/taoyao:*) dev_ok=1; break;; esac;
        done;
      fi;
      if [ "$dev_ok" -eq 0 ]; then
        for gp in ro.product.model ro.product.vendor.model ro.product.odm.model ro.product.bootimage.model; do
          v=$(getprop "$gp" 2>/dev/null | tr -d '\r');
          [ "$v" = "Xiaomi 12 Lite" ] && { dev_ok=1; break; };
        done;
      fi;
    fi;
    for dtf in /proc/device-tree/model /sys/firmware/devicetree/base/model; do
      if [ "$dev_ok" -eq 0 ] && [ -r "$dtf" ] && tr '\0' ' ' < "$dtf" 2>/dev/null | grep -qi 'taoyao'; then
        dev_ok=1;
      fi;
    done;
    for clf in "${TY_PROC_BOOTCONFIG:-/proc/bootconfig}" "${TY_PROC_CMDLINE:-/proc/cmdline}"; do
      if [ "$dev_ok" -eq 0 ] && [ -r "$clf" ] && grep -qiE 'taoyao|dsi_l9_42_02_0a_dsc_cmd' "$clf" 2>/dev/null; then
        dev_ok=1;
      fi;
    done;
  fi;
  if [ "$dev_ok" -ne 1 ]; then
    ty_abort_clean "!! Unsupported device (${cur_dev:-unknown}): this kernel is only for Xiaomi 12 Lite (taoyao).";
  fi;
}

ty_check_bootloader() {
  local vbs="" vds="" tok boot_done="" bc_file="${TY_PROC_BOOTCONFIG:-/proc/bootconfig}" cl_file="${TY_PROC_CMDLINE:-/proc/cmdline}";
  if command -v getprop >/dev/null 2>&1 && [ -z "${TY_TEST_MODE:-}" ] && [ -z "${TY_PROC_BOOTCONFIG:-}" ] && [ -z "${TY_PROC_CMDLINE:-}" ]; then
    boot_done=$(getprop sys.boot_completed 2>/dev/null | tr -d '\r');
  fi;
  if [ -r "$bc_file" ]; then
    vbs=$(sed -n 's/^androidboot\.verifiedbootstate[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$bc_file" | head -n 1);
    vds=$(sed -n 's/^androidboot\.vbmeta\.device_state[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$bc_file" | head -n 1);
  fi;
  if [ -r "$cl_file" ]; then
    for tok in $(cat "$cl_file" 2>/dev/null); do
      case "$tok" in
        androidboot.verifiedbootstate=*) [ -n "$vbs" ] || vbs="${tok#*=}";;
        androidboot.vbmeta.device_state=*) [ -n "$vds" ] || vds="${tok#*=}";;
      esac;
    done;
  fi;
  case "$vbs" in
    orange) return 0;;
    green|yellow|red)
      if [ "$boot_done" = "1" ]; then
        ty_print "! Note: Booted Android reports verifiedbootstate=$vbs (likely spoofed); proceeding.";
        return 0;
      fi;
      ty_abort_clean "!! The bootloader is LOCKED (verifiedbootstate=$vbs)." \
        "!! Unlock the bootloader before flashing custom boot/vendor_boot/dtbo images.";
      ;;
  esac;
  case "$vds" in
    unlocked) return 0;;
    locked)
      if [ "$boot_done" = "1" ]; then
        ty_print "! Note: Booted Android reports vbmeta.device_state=$vds (likely spoofed); proceeding.";
        return 0;
      fi;
      ty_abort_clean "!! The bootloader is LOCKED (vbmeta.device_state=$vds)." \
        "!! Unlock the bootloader before flashing custom boot/vendor_boot/dtbo images.";
      ;;
  esac;
  return 0;
}

# Check whether an OTA update just switched the next-boot active slot in GPT/bootctl
ty_slotflags() {
  local other next_idx next_slot disk lba_sz hdr_sig entries_lba num_ent ent_sz;
  case "$SLOT" in
    _a) other=_b;;
    _b) other=_a;;
    *) ty_abort_clean "!! Could not determine active A/B slot ($SLOT).";;
  esac;
  ty_meta "taoyao-slot: $SLOT";

  if [ "${SLOT_SELECT:-}" = "inactive" ]; then
    ty_abort_clean "!! Flashing inactive slot is disabled to prevent mixed-slot bricks.";
  fi;

  if command -v bootctl >/dev/null 2>&1 && [ -z "${TY_SKIP_BOOTCTL:-}" ]; then
    next_idx=$(bootctl get-active-boot-slot 2>/dev/null | tr -d '\r\n ');
    case "$next_idx" in
      0) next_slot=_a;;
      1) next_slot=_b;;
      *) next_slot="";;
    esac;
    if [ -n "$next_slot" ] && [ "$next_slot" != "$SLOT" ]; then
      ty_abort_clean "!! The bootloader will start slot $next_slot next (currently booted on $SLOT)." \
        "!! Reboot to recovery first so slot $next_slot becomes active, then flash this zip.";
    fi;
  fi;

  # Fallback raw GPT attribute check on parent UFS LUN of boot_a
  disk="";
  case "$DEV_BOOT" in
    /dev/block/sd[a-z][0-9]*) disk=$(printf '%s' "$DEV_BOOT" | sed 's/[0-9]*$//');;
  esac;
  [ -n "$disk" ] && [ -r "$disk" ] || return 0;

  for lba_sz in 4096 512; do
    hdr_sig=$(dd if="$disk" bs="$lba_sz" skip=1 count=1 2>/dev/null | dd bs=1 count=8 2>/dev/null);
    [ "$hdr_sig" = "EFI PART" ] && break;
    lba_sz="";
  done;
  [ -n "$lba_sz" ] || return 0;

  # Parse GPT entries for boot_a and boot_b byte 54 (bits 48..55 of attributes)
  entries_lba=2;
  num_ent=96;
  ent_sz=128;
  local b_a="" b_b="" idx=0 off name_ascii b54;
  while [ "$idx" -lt "$num_ent" ]; do
    off=$(( entries_lba * lba_sz + idx * ent_sz ));
    name_ascii=$(dd if="$disk" bs=1 skip=$((off + 56)) count=16 2>/dev/null | tr -d '\000');
    case "$name_ascii" in
      boot_a)
        b54=$(dd if="$disk" bs=1 skip=$((off + 54)) count=1 2>/dev/null | od -An -tu1 | tr -d ' ');
        b_a=$b54;
        ;;
      boot_b)
        b54=$(dd if="$disk" bs=1 skip=$((off + 54)) count=1 2>/dev/null | od -An -tu1 | tr -d ' ');
        b_b=$b54;
        ;;
    esac;
    [ -n "$b_a" ] && [ -n "$b_b" ] && break;
    idx=$((idx + 1));
  done;

  case "$b_a:$b_b" in
    [0-9]*:[0-9]*)
      local cur_b oth_b oth_unboot cur_act oth_act cur_pri oth_pri;
      if [ "$SLOT" = "_a" ]; then cur_b=$b_a; oth_b=$b_b; else cur_b=$b_b; oth_b=$b_a; fi;
      oth_unboot=$(( (oth_b >> 7) & 1 ));
      cur_act=$(( (cur_b >> 2) & 1 ));
      oth_act=$(( (oth_b >> 2) & 1 ));
      cur_pri=$(( cur_b & 3 ));
      oth_pri=$(( oth_b & 3 ));
      if [ "$oth_unboot" -eq 0 ]; then
        if { [ "$oth_act" -eq 1 ] && [ "$cur_act" -eq 0 ]; } || \
           { [ "$oth_act" -eq "$cur_act" ] && [ "$oth_pri" -gt "$cur_pri" ]; }; then
          ty_abort_clean "!! The bootloader will start slot $other next (GPT active/priority is on $other, current is $SLOT)." \
            "!! Reboot to recovery first so slot $other becomes active, then flash this zip.";
        fi;
      fi;
      ;;
  esac;
  return 0;
}

ty_check_payload() {
  local free_mb arm_magic fdt_magic dtbo_magic mod;
  free_mb=$(ty_free_mb "$AKHOME");
  if [ -n "$free_mb" ] && [ "$free_mb" -lt "$TY_MIN_TMP_MB" ]; then
    ty_abort_clean "!! Only $free_mb MiB free in $AKHOME (need at least $TY_MIN_TMP_MB MiB).";
  fi;

  [ -s "$AKHOME/vmods/kernel.release" ] || ty_abort_clean "!! No 6.12 vmods/kernel.release in zip.";
  TY_KREL=$(head -n 1 "$AKHOME/vmods/kernel.release" | tr -d '\r ' );
  case "$TY_KREL" in
    6.12.*-taoyao*) ;;
    *) ty_abort_clean "!! Bad kernel.release: $TY_KREL";;
  esac;
  ty_meta "taoyao-kernel: $TY_KREL";

  [ -s "$AKHOME/Image" ] || ty_abort_clean "!! No 6.12 Image in zip.";
  arm_magic=$(dd if="$AKHOME/Image" bs=1 skip=56 count=4 2>/dev/null);
  [ "$arm_magic" = "ARMd" ] || ty_abort_clean "!! No 6.12 ARM64 Image header in zip.";
  if ! strings "$AKHOME/Image" 2>/dev/null | grep -Fq "Linux version $TY_KREL "; then
    ty_abort_clean "!! Image is not the $TY_KREL kernel the modules were built for.";
  fi;

  [ -s "$AKHOME/dtb" ] || ty_abort_clean "!! No 6.12 dtb in zip.";
  fdt_magic=$(dd if="$AKHOME/dtb" bs=1 count=4 2>/dev/null | od -An -tx1 | tr -d ' \n');
  [ "$fdt_magic" = "d00dfeed" ] || ty_abort_clean "!! No 6.12 valid FDT header in dtb.";

  [ -s "$AKHOME/dtbo.img" ] || ty_abort_clean "!! No 6.12 dtbo.img in zip.";
  dtbo_magic=$(dd if="$AKHOME/dtbo.img" bs=1 count=4 2>/dev/null | od -An -tx1 | tr -d ' \n');
  [ "$dtbo_magic" = "d7b7ab1e" ] || ty_abort_clean "!! No 6.12 valid DTBO table header in dtbo.img.";

  [ -s "$AKHOME/vmods/modules.load" ] || ty_abort_clean "!! No 6.12 modules.load in zip.";
  while IFS= read -r mod; do
    mod=$(printf '%s' "$mod" | tr -d '\r ');
    [ -n "$mod" ] || continue;
    [ -s "$AKHOME/vmods/$mod" ] || ty_abort_clean "!! modules.load names $mod, which is not in the zip.";
  done < "$AKHOME/vmods/modules.load";
}

ty_locate_partitions() {
  DEV_BOOT=$(ty_find_part boot "$SLOT") || ty_abort_clean "!! Could not find boot$SLOT block device.";
  DEV_VBOOT=$(ty_find_part vendor_boot "$SLOT") || ty_abort_clean "!! Could not find vendor_boot$SLOT block device.";
  DEV_DTBO=$(ty_find_part dtbo "$SLOT") || ty_abort_clean "!! Could not find dtbo$SLOT block device.";
  SZ_BOOT=$(ty_part_size "$DEV_BOOT");
  SZ_VBOOT=$(ty_part_size "$DEV_VBOOT");
  SZ_DTBO=$(ty_part_size "$DEV_DTBO");
  for s in "$SZ_BOOT" "$SZ_VBOOT" "$SZ_DTBO"; do
    case "$s" in ''|0|*[!0-9]*) ty_abort_clean "!! Could not determine partition size for slot $SLOT.";; esac;
  done;
}

ty_is_recovery_propfile() {
  local f="$1";
  [ -r "$f" ] || return 1;
  grep -qE '^ro\.orangefox\.build=|^ro\.twrp\.|^ro\.(product\.|system\.|vendor\.|odm\.)?(name|flavor|description)=(fox_|twrp_|omni_)|^ro\.(system\.|vendor\.|odm\.|product\.)?build\.version\.release=99\.87\.36' "$f" 2>/dev/null
}

ty_is_real_rom_mp() {
  local mp="$1" q best="/" fstype="rootfs" x m t y pf ok_prop=0;
  q=$(readlink -f "$mp" 2>/dev/null) || return 1;
  [ -n "$q" ] && [ -d "$q" ] || return 1;
  if [ -z "${TY_TEST_MODE:-}" ] && [ -r /proc/mounts ]; then
    while read -r x m t y; do
      case "$q/" in
        "${m%/}"/*)
          if [ "${#m}" -ge "${#best}" ]; then
            best="$m";
            fstype="$t";
          fi;
          ;;
      esac;
    done < /proc/mounts;
    case "$fstype" in
      rootfs|tmpfs|ramfs) return 1;;
    esac;
    if [ "$best" = "/" ] && [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ]; then
      return 1;
    fi;
  fi;
  for pf in "$q/build.prop" "$q/etc/build.prop" "$q/system/build.prop"; do
    if [ -r "$pf" ] && ! ty_is_recovery_propfile "$pf"; then
      ok_prop=1;
      break;
    fi;
  done;
  [ "$ok_prop" -eq 1 ]
}

ty_try_ro_mount() {
  local dev="$1" mp="$2" mbin;
  mount -t erofs -o ro "$dev" "$mp" 2>/dev/null && return 0;
  mount -t ext4 -o ro "$dev" "$mp" 2>/dev/null && return 0;
  mount -t f2fs -o ro "$dev" "$mp" 2>/dev/null && return 0;
  mount -o ro "$dev" "$mp" 2>/dev/null && return 0;
  for mbin in /system/bin/mount /sbin/mount; do
    [ -x "$mbin" ] || continue;
    "$mbin" -t erofs -o ro "$dev" "$mp" 2>/dev/null && return 0;
    "$mbin" -t ext4 -o ro "$dev" "$mp" 2>/dev/null && return 0;
    "$mbin" -o ro "$dev" "$mp" 2>/dev/null && return 0;
  done;
  return 1;
}

ty_mount_ro_part() {
  local part="$1" mp dev of_dev cands;
  cands="/$part /system_root/$part /mnt/system/$part /mnt/vendor/$part";
  [ "$part" = "system" ] && cands="/system /system_root/system /system_root /mnt/system/system";
  for mp in $cands; do
    if ty_is_real_rom_mp "$mp"; then
      if [ "$part" = "system" ] && [ -r "$mp/system/build.prop" ] && ! ty_is_recovery_propfile "$mp/system/build.prop"; then
        printf '%s' "$mp/system";
      else
        printf '%s' "$mp";
      fi;
      return 0;
    fi;
  done;
  dev=$(ty_find_part "$part" "$SLOT" || true);
  if [ -z "$dev" ] && command -v getprop >/dev/null 2>&1; then
    of_dev=$(getprop "orangefox.${part}.block_device" 2>/dev/null | tr -d '\r ');
    [ -n "$of_dev" ] && [ -e "$of_dev" ] && dev="$of_dev";
  fi;
  [ -n "$dev" ] || return 1;
  mp="$AKHOME/stage/mnt_$part";
  mkdir -p "$mp" || return 1;
  if ty_try_ro_mount "$dev" "$mp"; then
    if [ "$part" = "system" ] && [ -r "$mp/system/build.prop" ] && ! ty_is_recovery_propfile "$mp/system/build.prop"; then
      printf '%s' "$mp/system";
      return 0;
    elif { [ -r "$mp/build.prop" ] && ! ty_is_recovery_propfile "$mp/build.prop"; } || \
         { [ -r "$mp/etc/build.prop" ] && ! ty_is_recovery_propfile "$mp/etc/build.prop"; }; then
      printf '%s' "$mp";
      return 0;
    fi;
    umount "$mp" 2>/dev/null || umount -l "$mp" 2>/dev/null || true;
  fi;
  rmdir "$mp" 2>/dev/null || true;
  return 1;
}

ty_prop_from_files() {
  local key="$1" f v;
  shift;
  for f in "$@"; do
    [ -r "$f" ] || continue;
    v=$(grep "^${key}=" "$f" 2>/dev/null | tail -n 1 | cut -d= -f2- | tr -d '\r');
    if [ -n "$v" ]; then
      printf '%s' "$v";
      return 0;
    fi;
  done;
  return 1;
}

ty_detect_rom() {
  local sys_mp="" prd_mp="" miext_mp="" sysext_mp="" vnd_mp="" odm_mp="" myman_mp="" myprd_mp="" mystock_mp="";
  local sys_props="" odm_props="" vnd_props="" iv="" im="" ic="" override="";
  local is_greeshan=0 is_xiaomieu=0 is_xiaomi_vnd=0 is_xiaomi_sys=0 of_inc="" of_fpr="";

  if [ -n "${TY_TEST_ROOT:-}" ]; then
    [ -d "$TY_TEST_ROOT/system" ] && sys_mp="$TY_TEST_ROOT/system";
    [ -d "$TY_TEST_ROOT/product" ] && prd_mp="$TY_TEST_ROOT/product";
    [ -d "$TY_TEST_ROOT/mi_ext" ] && miext_mp="$TY_TEST_ROOT/mi_ext";
    [ -d "$TY_TEST_ROOT/system_ext" ] && sysext_mp="$TY_TEST_ROOT/system_ext";
    [ -d "$TY_TEST_ROOT/vendor" ] && vnd_mp="$TY_TEST_ROOT/vendor";
    [ -d "$TY_TEST_ROOT/odm" ] && odm_mp="$TY_TEST_ROOT/odm";
    [ -d "$TY_TEST_ROOT/my_manifest" ] && myman_mp="$TY_TEST_ROOT/my_manifest";
    [ -d "$TY_TEST_ROOT/my_product" ] && myprd_mp="$TY_TEST_ROOT/my_product";
    [ -d "$TY_TEST_ROOT/my_stock" ] && mystock_mp="$TY_TEST_ROOT/my_stock";
  else
    sys_mp=$(ty_mount_ro_part system || true);
    prd_mp=$(ty_mount_ro_part product || true);
    miext_mp=$(ty_mount_ro_part mi_ext || true);
    sysext_mp=$(ty_mount_ro_part system_ext || true);
    vnd_mp=$(ty_mount_ro_part vendor || true);
    odm_mp=$(ty_mount_ro_part odm || true);
    myman_mp=$(ty_mount_ro_part my_manifest || true);
    myprd_mp=$(ty_mount_ro_part my_product || true);
    mystock_mp=$(ty_mount_ro_part my_stock || true);
  fi;

  # ColorOS ports may merge my_manifest/my_product/my_stock inside system root
  if [ -n "$sys_mp" ]; then
    local _sroot="$sys_mp";
    case "$_sroot" in
      */system)
        if [ -d "${_sroot%/system}/my_manifest" ] || [ -d "${_sroot%/system}/my_product" ] || [ -d "${_sroot%/system}/my_stock" ]; then
          _sroot="${_sroot%/system}";
        fi;
        ;;
    esac;
    [ -z "$myman_mp" ] && [ -d "$_sroot/my_manifest" ] && myman_mp="$_sroot/my_manifest";
    [ -z "$myprd_mp" ] && [ -d "$_sroot/my_product" ] && myprd_mp="$_sroot/my_product";
    [ -z "$mystock_mp" ] && [ -d "$_sroot/my_stock" ] && mystock_mp="$_sroot/my_stock";
  fi;

  TY_VENDOR_MP="$vnd_mp";
  # Place /system/build.prop first and mi_ext last so stale HyperOS mi_ext in super
  # does not override ROM metadata or custom ROM detection. Keep odm separate so
  # donor AOSP/EvoX odm props never override ColorOS system detection.
  for f in \
    ${sys_mp:+"$sys_mp/build.prop" "$sys_mp/system/build.prop"} \
    ${prd_mp:+"$prd_mp/etc/build.prop"} \
    ${sysext_mp:+"$sysext_mp/etc/build.prop"} \
    ${myman_mp:+"$myman_mp/build.prop" "$myman_mp/etc/build.prop"} \
    ${myprd_mp:+"$myprd_mp/build.prop" "$myprd_mp/etc/build.prop"} \
    ${mystock_mp:+"$mystock_mp/build.prop" "$mystock_mp/etc/build.prop"} \
    ${miext_mp:+"$miext_mp/etc/build.prop"}; do
    if [ -r "$f" ] && ! ty_is_recovery_propfile "$f"; then
      sys_props="$sys_props $f";
    fi;
  done;
  for f in ${odm_mp:+"$odm_mp/etc/build.prop" "$odm_mp/build.prop"}; do
    if [ -r "$f" ] && ! ty_is_recovery_propfile "$f"; then
      odm_props="$odm_props $f";
    fi;
  done;
  for f in ${vnd_mp:+"$vnd_mp/build.prop" "$vnd_mp/etc/build.prop"}; do
    if [ -r "$f" ] && ! ty_is_recovery_propfile "$f"; then
      vnd_props="$vnd_props $f";
    fi;
  done;

  # Metadata for info.txt
  if [ -n "$sys_props" ] || [ -n "$odm_props" ] || [ -n "$vnd_props" ]; then
    # shellcheck disable=SC2086
    TY_ROM_FPR=$(ty_prop_from_files ro.build.fingerprint $sys_props $odm_props $vnd_props || \
                 ty_prop_from_files ro.system.build.fingerprint $sys_props || \
                 ty_prop_from_files ro.vendor.build.fingerprint $vnd_props || true);
    # shellcheck disable=SC2086
    TY_ROM_UTC=$(ty_prop_from_files ro.build.date.utc $sys_props $odm_props $vnd_props || true);
    [ -n "$TY_ROM_UTC" ] && TY_ROM_FROM="file";
    # shellcheck disable=SC2086
    TY_ROM_DATE=$(ty_prop_from_files ro.build.date $sys_props $odm_props $vnd_props || true);
    # shellcheck disable=SC2086
    TY_ROM_INC=$(ty_prop_from_files ro.build.version.incremental $sys_props $odm_props $vnd_props || true);
  fi;
  if [ -z "$TY_ROM_FPR" ] && command -v getprop >/dev/null 2>&1 && [ -z "${TY_TEST_ROOT:-}" ]; then
    # Only fall back to ro.build.* getprop in booted Android, or orangefox.system.* in OrangeFox
    if [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ]; then
      TY_ROM_FPR=$(getprop ro.build.fingerprint 2>/dev/null);
      TY_ROM_UTC=$(getprop ro.build.date.utc 2>/dev/null);
      [ -n "$TY_ROM_UTC" ] && TY_ROM_FROM="getprop";
      TY_ROM_DATE=$(getprop ro.build.date 2>/dev/null);
      TY_ROM_INC=$(getprop ro.build.version.incremental 2>/dev/null);
    else
      of_fpr=$(getprop orangefox.system.fingerprint 2>/dev/null | tr -d '\r');
      of_inc=$(getprop orangefox.system.incremental 2>/dev/null | tr -d '\r');
      if [ -n "$of_fpr" ]; then
        TY_ROM_FPR="$of_fpr";
        TY_ROM_INC="$of_inc";
        TY_ROM_FROM="orangefox";
      fi;
    fi;
  fi;

  # shellcheck disable=SC2086
  [ -n "$vnd_props" ] && iv=$(ty_prop_from_files ro.vendor.build.version.incremental $vnd_props || true);
  if [ -n "$sys_props" ]; then
    # Do NOT check ro.miui.ui.version.name alone (some custom AOSP ROMs set it for MiuiCamera)
    for k in ro.mi.os.version.incremental ro.mi.os.version.name; do
      # shellcheck disable=SC2086
      im=$(ty_prop_from_files "$k" $sys_props || true);
      [ -n "$im" ] && break;
    done;
    # Check ColorOS / OxygenOS / OPLUS ports FIRST so donor AOSP props cannot shadow them
    # shellcheck disable=SC2086
    if v=$(ty_prop_from_files ro.build.version.oplusrom $sys_props || \
           ty_prop_from_files ro.oplus.version.my_stock $sys_props || \
           ty_prop_from_files ro.oplus.version.my_product $sys_props || \
           ty_prop_from_files ro.rom.different.tunes $sys_props || true) && [ -n "$v" ]; then
      ic="ColorOS-$v"; TY_ROM_VER="$v";
    # shellcheck disable=SC2086
    elif v=$(ty_prop_from_files ro.product.system.brand $sys_props || true) && \
         printf '%s\n' "$v" | grep -qiE '^(OnePlus|OPPO|realme)$'; then
      ic="ColorOS";
    # shellcheck disable=SC2086
    elif v=$(ty_prop_from_files ro.evolution.build.version $sys_props || ty_prop_from_files ro.evolution.version $sys_props || true) && [ -n "$v" ]; then
      ic="EvolutionX-$v"; TY_ROM_VER="$v";
    elif v=$(ty_prop_from_files ro.crdroid.build.version $sys_props || ty_prop_from_files ro.crdroid.version $sys_props || true) && [ -n "$v" ]; then
      ic="crDroid-$v"; TY_ROM_VER="$v";
    elif v=$(ty_prop_from_files ro.lineage.version $sys_props || ty_prop_from_files ro.lineage.build.version $sys_props || ty_prop_from_files ro.modversion $sys_props || true) && [ -n "$v" ]; then
      ic="LineageOS-$v"; TY_ROM_VER="$v";
    elif v=$(ty_prop_from_files org.pixelos.version $sys_props || ty_prop_from_files ro.pixelos.version $sys_props || true) && [ -n "$v" ]; then
      ic="PixelOS-$v"; TY_ROM_VER="$v";
    elif v=$(ty_prop_from_files org.pixelexperience.version $sys_props || ty_prop_from_files ro.pixelexperience.version $sys_props || true) && [ -n "$v" ]; then
      ic="PixelExperience-$v"; TY_ROM_VER="$v";
    elif v=$(ty_prop_from_files ro.aospa.version $sys_props || ty_prop_from_files ro.pa.version $sys_props || true) && [ -n "$v" ]; then
      ic="AOSPA-$v"; TY_ROM_VER="$v";
    elif v=$(ty_prop_from_files ro.derpfest.version $sys_props || ty_prop_from_files ro.matrixx.version $sys_props || ty_prop_from_files ro.rising.version $sys_props || ty_prop_from_files ro.cherish.version $sys_props || ty_prop_from_files ro.infinity.version $sys_props || true) && [ -n "$v" ]; then
      ic="AOSP-$v"; TY_ROM_VER="$v";
    fi;
  fi;
  if [ -z "$ic" ] && [ -n "$odm_props" ]; then
    # shellcheck disable=SC2086
    if v=$(ty_prop_from_files ro.product.odm.brand $odm_props || true) && \
       printf '%s\n' "$v" | grep -qiE '^(OnePlus|OPPO|realme)$'; then
      ic="ColorOS";
    fi;
  fi;
  if [ -z "$ic" ] && [ -n "${TY_ROM_FPR:-}" ] && \
     printf '%s\n' "$TY_ROM_FPR" | grep -qiE '^(OnePlus|OPPO|realme)/'; then
    ic="ColorOS";
  fi;

  # Detect MIUI/HyperOS custom derivatives (Greeshan, Xiaomi.eu, Pulse, EliteROM, weekly/port builds)
  if [ -n "$sys_props" ] || [ -n "$vnd_props" ]; then
    # shellcheck disable=SC2086
    if v=$(ty_prop_from_files ro.compiler.repo $sys_props $vnd_props || ty_prop_from_files ro.translation.build $sys_props $vnd_props || true) && \
       printf '%s\n' "$v" | grep -qi 'greeshan'; then
      is_greeshan=1;
    fi;
    # shellcheck disable=SC2086
    if v=$(ty_prop_from_files ro.product.mod_device $sys_props $vnd_props || ty_prop_from_files ro.build.host $sys_props $vnd_props || true) && \
       printf '%s\n' "$v" | grep -qiE 'xiaomieu|xiaomi\.eu'; then
      is_xiaomieu=1;
    fi;
  fi;

  if [ -n "$iv" ] && printf '%s\n' "$iv" | grep -qE '^(V|OS)[0-9]+\.[0-9]+'; then
    is_xiaomi_vnd=1;
  elif [ -n "$vnd_mp" ] && [ -r "$vnd_mp/etc/fstab.default" ] && \
       grep -vE '^[[:space:]]*#' "$vnd_mp/etc/fstab.default" 2>/dev/null | grep -qE '[[:space:]]/mnt/vendor/mi_ext[[:space:]]'; then
    is_xiaomi_vnd=1;
  fi;

  if [ -z "$ic" ] && [ -n "$sys_props" ]; then
    local sys_flv="";
    # shellcheck disable=SC2086
    sys_flv=$(ty_prop_from_files ro.build.flavor $sys_props || ty_prop_from_files ro.system.build.flavor $sys_props || true);
    if [ -n "$im" ] || [ "$is_greeshan" -eq 1 ] || [ "$is_xiaomieu" -eq 1 ]; then
      is_xiaomi_sys=1;
    elif printf '%s\n' "$sys_flv" | grep -qE '^missi'; then
      is_xiaomi_sys=1;
    fi;
  fi;
  if [ -z "$sys_props" ] && [ -z "$vnd_props" ] && [ -n "$of_inc" ] && \
     printf '%s\n' "$of_inc" | grep -qE '^(V|OS)[0-9]+\.[0-9]+'; then
    im="$of_inc";
  fi;

  [ -z "$TY_ROM_VER" ] && [ -n "$im" ] && TY_ROM_VER="$im";
  [ -z "$TY_ROM_VER" ] && [ -n "$iv" ] && TY_ROM_VER="$iv";

  local rom_prefix="HyperOS";
  [ "$is_greeshan" -eq 1 ] && rom_prefix="Greeshan HyperOS";
  [ "$is_xiaomieu" -eq 1 ] && rom_prefix="Xiaomi.eu HyperOS";

  # Classify ROM only from verified vendor/system partition files.
  if [ "$is_xiaomi_vnd" -eq 1 ]; then
    local x_ipa="0" x_ipa_tag="native";
    if printf '%s\n' "${iv:-$im}" | grep -qE '^V13\.'; then
      x_ipa="1";
      x_ipa_tag="stock MIUI 13";
    fi;
    if [ -n "$ic" ]; then
      TY_ROM_STATE="gsi_stock_vendor";
      TY_ROM_LABEL="$ic";
      TY_IPA_STOCK="$x_ipa";
      TY_IPA_REASON="$x_ipa: custom, $ic, Xiaomi vendor ${iv:-mi_ext} ($x_ipa_tag)";
    else
      TY_ROM_STATE="stock";
      TY_ROM_LABEL="$rom_prefix ${im:-${iv:-stock}}";
      TY_IPA_STOCK="$x_ipa";
      TY_IPA_REASON="$x_ipa: $TY_ROM_LABEL, vendor ${iv:-mi_ext} ($x_ipa_tag)";
    fi;
  elif [ -n "$ic" ]; then
    TY_ROM_STATE="custom";
    TY_ROM_LABEL="$ic";
    case "$ic" in
      ColorOS*)
        TY_IPA_STOCK="-1";
        TY_IPA_REASON="auto: $ic, vendor ${iv:-custom} (kernel auto-detect)";
        ;;
      *)
        TY_IPA_STOCK="0";
        TY_IPA_REASON="0: custom, $ic, vendor built with ROM (${iv:-unnumbered})";
        ;;
    esac;
  elif [ "$is_xiaomi_sys" -eq 1 ] || [ -n "$im" ]; then
    local x_ipa="-1" x_ipa_lbl="auto" x_ipa_tag="vendor unmounted, kernel auto-detect";
    if printf '%s\n' "${im:-$iv}" | grep -qE '^V13\.'; then
      x_ipa="1"; x_ipa_lbl="1"; x_ipa_tag="MIUI 13";
    elif printf '%s\n' "${im:-$iv}" | grep -qE '^(V14|V816|OS[0-9]+)\.'; then
      x_ipa="0"; x_ipa_lbl="0"; x_ipa_tag="native";
    fi;
    TY_ROM_STATE="stock";
    TY_ROM_LABEL="$rom_prefix ${im:-${iv:-stock}}";
    TY_IPA_STOCK="$x_ipa";
    TY_IPA_REASON="$x_ipa_lbl: $TY_ROM_LABEL ($x_ipa_tag)";
  elif [ -n "$vnd_props" ]; then
    # Readable non-Xiaomi, non-recovery vendor partition -> custom AOSP ROM
    TY_ROM_STATE="custom";
    TY_ROM_LABEL="AOSP";
    TY_IPA_STOCK="0";
    TY_IPA_REASON="0: custom, AOSP, vendor built ${iv:-generic}";
  else
    TY_ROM_STATE="unknown";
    TY_IPA_STOCK="-1";
    TY_IPA_REASON="auto: ROM not recognised (super/vendor not mounted)";
  fi;

  if [ -n "$vnd_props" ] && [ -n "$vnd_mp" ] && [ ! -e "$vnd_mp/bin/ipacm" ]; then
    TY_IPA_STOCK="0";
    TY_IPA_REASON="0: $TY_IPA_REASON (no /vendor/bin/ipacm)";
  fi;

  # Explicit user override files take top precedence
  for d in "$AKHOME" /tmp $TY_STORES; do
    if [ -e "$d/taoyao-ipa-stock" ]; then
      override="1"; TY_IPA_STOCK="1"; TY_IPA_REASON="1: forced by $d/taoyao-ipa-stock"; break;
    elif [ -e "$d/taoyao-ipa-native" ]; then
      override="0"; TY_IPA_STOCK="0"; TY_IPA_REASON="0: forced by $d/taoyao-ipa-native"; break;
    fi;
  done;

  # Audio FE PCM numbering check:
  # Card 0 on taoyao is lahaina-yupikidp-snd-card, so QTI AudioHAL loads the FIRST
  # existing XML starting with audio_platform_info_yupikidp.xml. On both Stock HyperOS
  # and Evolution X / crDroid / LineageOS, yupikidp.xml uses Xiaomi's shifted FE map
  # (fe_num_stock=1: 33=Primary MI2S TX_Hostless, 47/48=USRX/USTX). Only switch to 0
  # if the active XML explicitly maps shifted usecases (e.g. ULTRASOUND_RX=46 or
  # SPKR_CALIB_TX=33 in a non-yupikidp XML) or taoyao-audio-aosp override is present.
  local axml="" fxml="" apcm="" audio_override="";
  if [ -n "$vnd_mp" ]; then
    for fxml in \
      "$vnd_mp/etc/audio/sku_yupik/audio_platform_info_yupikidp.xml" \
      "$vnd_mp/etc/audio/sku_yupik/audio_platform_info_intcodec.xml" \
      "$vnd_mp/etc/audio/sku_yupik/audio_platform_info.xml" \
      "$vnd_mp/etc/audio_platform_info_yupikidp.xml" \
      "$vnd_mp/etc/audio_platform_info_intcodec.xml" \
      "$vnd_mp/etc/audio_platform_info.xml"; do
      if [ -r "$fxml" ]; then
        axml="$fxml";
        break;
      fi;
    done;
  fi;
  if [ -n "$axml" ]; then
    apcm=$(awk '
      /<pcm_ids>/ { in_pcm = 1 }
      /<\/pcm_ids>/ { in_pcm = 0 }
      in_pcm && /USECASE_AUDIO_ULTRASOUND_RX/ {
        if (match($0, /id="[0-9]+"/)) {
          print "usrx:" substr($0, RSTART + 4, RLENGTH - 5);
          exit;
        }
      }
      in_pcm && /USECASE_AUDIO_SPKR_CALIB_TX/ {
        if (match($0, /id="[0-9]+"/)) {
          print "spkcal:" substr($0, RSTART + 4, RLENGTH - 5);
          exit;
        }
      }
    ' "$axml" 2>/dev/null || true);
    case "${axml##*/}:$apcm" in
      *:usrx:46)
        TY_AUDIO_STOCK="0";
        TY_AUDIO_REASON="0: unshifted FE map ($apcm in ${axml##*/})";
        ;;
      audio_platform_info_yupikidp.xml:*)
        TY_AUDIO_STOCK="1";
        TY_AUDIO_REASON="1: taoyao yupikidp FE map (${axml##*/})";
        ;;
      *:spkcal:33)
        TY_AUDIO_STOCK="0";
        TY_AUDIO_REASON="0: unshifted FE map ($apcm in ${axml##*/})";
        ;;
      *)
        TY_AUDIO_STOCK="1";
        TY_AUDIO_REASON="1: stock FE map (${axml##*/})";
        ;;
    esac;
  elif [ "$TY_ROM_STATE" != "unknown" ]; then
    TY_AUDIO_STOCK="1";
    TY_AUDIO_REASON="1: default taoyao FE map ($TY_ROM_STATE)";
  else
    TY_AUDIO_STOCK="-1";
    TY_AUDIO_REASON="auto: deferred to vendor_boot check";
  fi;
  for d in "$AKHOME" /tmp $TY_STORES; do
    if [ -e "$d/taoyao-audio-stock" ]; then
      audio_override="1"; TY_AUDIO_STOCK="1"; TY_AUDIO_REASON="1: forced by $d/taoyao-audio-stock"; break;
    elif [ -e "$d/taoyao-audio-aosp" ]; then
      audio_override="0"; TY_AUDIO_STOCK="0"; TY_AUDIO_REASON="0: forced by $d/taoyao-audio-aosp"; break;
    fi;
  done;

  # Displayfeature HAL check: ONLY enable if composer-service actually links/uses displayfeature
  if [ -n "$vnd_mp" ] && [ -r "$vnd_mp/bin/hw/vendor.qti.hardware.display.composer-service" ]; then
    if strings "$vnd_mp/bin/hw/vendor.qti.hardware.display.composer-service" 2>/dev/null | grep -q "displayfeature"; then
      TY_DISPFEAT="1";
    else
      TY_DISPFEAT="0";
    fi;
  elif [ "$TY_ROM_STATE" = "stock" ] || [ "$TY_ROM_STATE" = "gsi_stock_vendor" ]; then
    TY_DISPFEAT="1";
  elif [ "$TY_ROM_STATE" = "custom" ]; then
    TY_DISPFEAT="0";
  else
    TY_DISPFEAT="keep";
  fi;

  if [ "$TY_ROM_STATE" = "unknown" ] && [ -z "$override" ]; then
    ty_print "! Warning: IPA: super/vendor not mounted; will infer IPA UAPI from vendor_boot ramdisk (or create taoyao-ipa-stock / taoyao-ipa-native to override).";
  else
    ty_print "- ROM & IPA UAPI: $TY_IPA_REASON";
  fi;
  if [ "$TY_AUDIO_STOCK" != "-1" ] || [ -n "$audio_override" ]; then
    ty_print "- Audio FE PCM map: $TY_AUDIO_REASON";
  fi;
}

ty_is_hybrid_recovery_rd() {
  local vrd="$1";
  [ -d "$vrd/twres" ] || ls "$vrd/sbin/fox"* >/dev/null 2>&1 || \
    grep -qE '^(ro\.)?orangefox\.|^ro\.twrp\.' \
      "$vrd/prop.default" "$vrd/default.prop" "$vrd/first_stage_ramdisk/prop.default" 2>/dev/null;
}

# Cross-check unpacked vendor_boot ramdisk against super ROM to prevent two-way mixed-slot bricks
ty_check_mixed_slot() {
  local vrd="$1" rd_kind="unknown" fstab="" pdef="" has_qcom_fstab=0;
  if [ "${TY_IS_HYBRID_RD:-0}" -eq 1 ] || ty_is_hybrid_recovery_rd "$vrd"; then
    TY_RD_KIND="hybrid";
    return 0;
  fi;
  for f in "$vrd/first_stage_ramdisk/fstab.qcom" "$vrd/fstab.qcom"; do
    [ -r "$f" ] && { fstab="$f"; has_qcom_fstab=1; break; };
  done;
  if [ -z "$fstab" ]; then
    for f in "$vrd/first_stage_ramdisk/fstab.default" "$vrd/fstab.default"; do
      [ -r "$f" ] && { fstab="$f"; break; };
    done;
  fi;
  for f in "$vrd/prop.default" "$vrd/default.prop" "$vrd/first_stage_ramdisk/prop.default"; do
    [ -r "$f" ] && { pdef="$f"; break; };
  done;

  if [ -d "$vrd/lib/modules/5.4-gki" ] || [ -d "$vrd/first_stage_ramdisk/lib/modules/5.4-gki" ]; then
    rd_kind="stock";
  elif [ -n "$pdef" ] && grep -qE '^ro\.(lineage|evolution|crdroid|pixelexperience|pixelos|aospa|derpfest|matrixx|rising|cherish|infinity)\.' "$pdef" 2>/dev/null; then
    rd_kind="custom";
  elif [ -n "$fstab" ]; then
    if grep -vE '^[[:space:]]*#' "$fstab" 2>/dev/null | \
         grep -qE '[[:space:]]/mnt/vendor/mi_ext[[:space:]]|[[:space:]]mi_ext[[:space:]]'; then
      rd_kind="stock";
    elif [ "$has_qcom_fstab" -eq 1 ]; then
      rd_kind="custom";
    fi;
  fi;
  TY_RD_KIND="$rd_kind";

  if [ "$TY_ROM_STATE" = "stock" ] && [ "$rd_kind" = "custom" ]; then
    ty_abort_clean "!! Mixed slot detected on slot $SLOT: system/vendor is $TY_ROM_LABEL, but vendor_boot$SLOT has a custom AOSP ramdisk." \
      "!! Flash the matching stock vendor_boot$SLOT first.";
  fi;
  if [ "$TY_ROM_STATE" = "custom" ] && [ "$rd_kind" = "stock" ]; then
    ty_abort_clean "!! Mixed slot detected on slot $SLOT: system/vendor is $TY_ROM_LABEL, but vendor_boot$SLOT has a stock Xiaomi ramdisk." \
      "!! Flash your ROM's vendor_boot$SLOT first.";
  fi;
}

ty_filter_cmdline() {
  local mode="$1" old="$2" out="" tok keep_df=0 keep_aud=0 keep_ipa=0 noglob=0;
  case "$-" in *f*) noglob=1;; esac;
  set -f;
  for tok in $old; do
    case "$tok" in
      clk_ignore_unused|pd_ignore_unused|androidboot.init_fatal_reboot_target=*) continue;;
      sysctl.kernel.firmware_config.force_sysfs_fallback=*) continue;;
      bpf_kver_spoof=*) continue;;
      ipam.uapi_stock=*)
        if [ "$mode" = "vboot" ] && [ "$TY_IPA_STOCK" = "-1" ]; then
          out="${out:+$out }$tok";
          keep_ipa=1;
        fi;
        continue;;
      machine_dlkm.fe_num_stock=*)
        if [ "$mode" = "vboot" ] && [ "$TY_AUDIO_STOCK" = "-1" ]; then
          out="${out:+$out }$tok";
          keep_aud=1;
        fi;
        continue;;
      xiaomi.displayfeature|xiaomi.displayfeature=*)
        if [ "$mode" = "vboot" ] && [ "$TY_DISPFEAT" = "keep" ]; then
          out="${out:+$out }$tok";
          keep_df=1;
        fi;
        continue;;
    esac;
    out="${out:+$out }$tok";
  done;
  [ "$noglob" -eq 0 ] && set +f;
  if [ "$mode" = "vboot" ]; then
    out="${out:+$out }sysctl.kernel.firmware_config.force_sysfs_fallback=1";
    if [ "$TY_DISPFEAT" = "1" ] && [ "$keep_df" -eq 0 ]; then
      out="${out:+$out }xiaomi.displayfeature=1";
    fi;
    case "$TY_IPA_STOCK" in
      0|1) [ "$keep_ipa" -eq 0 ] && out="${out:+$out }ipam.uapi_stock=$TY_IPA_STOCK";;
    esac;
    case "$TY_AUDIO_STOCK" in
      0|1) [ "$keep_aud" -eq 0 ] && out="${out:+$out }machine_dlkm.fe_num_stock=$TY_AUDIO_STOCK";;
    esac;
  fi;
  printf '%s' "$out";
}

ty_write_header_cmdline() {
  local hdr="$1" new_cl="$2" max_len="$3" label="$4" cl_len;
  cl_len=${#new_cl};
  if [ "$cl_len" -gt "$max_len" ]; then
    ty_abort_clean "!! $label command line would be $cl_len bytes (limit $max_len).";
  fi;
  CL="$new_cl" awk '
    BEGIN { cl = ENVIRON["CL"]; set = 0 }
    /^cmdline=/ { print "cmdline=" cl; set = 1; next }
    { print }
    END { if (!set && cl != "") print "cmdline=" cl }
  ' "$hdr" > "$hdr.new" && mv -f "$hdr.new" "$hdr";
}

ty_detect_comp() {
  local info="$1" key="$2";
  sed -n "s/^${key}[[:space:]]*\\[\\([^]]*\\)\\].*/\\1/p" "$info" | head -n 1;
}

ty_stage_images() {
  local raw="$AKHOME/stage/raw" vb_dir="$AKHOME/stage/vboot" b_dir="$AKHOME/stage/boot";
  local hv vb_comp cpio_target rd_dir n_ko n_load old_cl new_cl fw fw_copied=0;
  mkdir -p "$raw" "$vb_dir" "$b_dir" || ty_abort_clean "!! Failed to create staging directories.";

  ty_print "- Reading current boot$SLOT, vendor_boot$SLOT and dtbo$SLOT...";
  cat "$DEV_BOOT" > "$raw/boot.img" || ty_abort_clean "!! Failed to read boot$SLOT.";
  cat "$DEV_VBOOT" > "$raw/vendor_boot.img" || ty_abort_clean "!! Failed to read vendor_boot$SLOT.";
  cat "$DEV_DTBO" > "$raw/dtbo.img" || ty_abort_clean "!! Failed to read dtbo$SLOT.";

  # 1. Stage and test-repack vendor_boot (magiskboot unpack returns 3 for vendor_boot, 0 for boot, 1 on error)
  local unpack_rc=0;
  (cd "$vb_dir" && magiskboot unpack -h "$raw/vendor_boot.img" > unpack.info 2>&1) || unpack_rc=$?;
  case "$unpack_rc" in
    0|3) ;;
    *) ty_abort_clean "!! Failed to unpack vendor_boot$SLOT (rc=$unpack_rc).";;
  esac;
  hv=$(sed -n 's/^HEADER_VER[[:space:]]*\[\([0-9]*\)\].*/\1/p' "$vb_dir/unpack.info" | head -n 1);
  [ "$hv" = "3" ] || ty_abort_clean "!! vendor_boot$SLOT has header version ${hv:-unknown} (expected 3).";
  [ -f "$vb_dir/header" ] || ty_abort_clean "!! vendor_boot$SLOT unpacked without header.";
  [ -f "$vb_dir/dtb" ] || ty_abort_clean "!! vendor_boot$SLOT has no DTB section.";

  # Handle single ramdisk.cpio or vendor_ramdisk/*.cpio (v3 typically uses ramdisk.cpio)
  cpio_target="";
  if [ -f "$vb_dir/ramdisk.cpio" ]; then
    cpio_target="$vb_dir/ramdisk.cpio";
  elif [ -f "$vb_dir/vendor_ramdisk/ramdisk.cpio" ]; then
    cpio_target="$vb_dir/vendor_ramdisk/ramdisk.cpio";
  else
    for f in "$vb_dir"/vendor_ramdisk/*.cpio; do
      [ -f "$f" ] && { cpio_target="$f"; break; };
    done;
  fi;
  [ -n "$cpio_target" ] || ty_abort_clean "!! vendor_boot$SLOT has no ramdisk cpio archive.";

  local vb_was_comp=0;
  vb_comp=$(magiskboot decompress "$cpio_target" "$vb_dir/rd.raw" 2>&1 | sed -n 's/.*\[\(.*\)\].*/\1/p' | head -n 1);
  if [ -s "$vb_dir/rd.raw" ]; then
    mv -f "$vb_dir/rd.raw" "$cpio_target";
    vb_was_comp=1;
    [ -n "$vb_comp" ] || vb_comp=$(ty_detect_comp "$vb_dir/unpack.info" RAMDISK_FMT);
  else
    rm -f "$vb_dir/rd.raw";
    vb_comp=$(ty_detect_comp "$vb_dir/unpack.info" RAMDISK_FMT);
    [ -n "$vb_comp" ] || vb_comp="raw";
  fi;

  rd_dir="$vb_dir/rd_tree";
  mkdir -p "$rd_dir";
  (cd "$rd_dir" && EXTRACT_UNSAFE_SYMLINKS=1 cpio -idmu < "$cpio_target" >/dev/null 2>&1) || \
    ty_abort_clean "!! Failed to extract vendor_boot$SLOT ramdisk cpio.";
  rm -f "$cpio_target";

  old_cl=$(sed -n 's/^cmdline=//p' "$vb_dir/header" | head -n 1);
  TY_IS_HYBRID_RD=0;
  if ty_is_hybrid_recovery_rd "$rd_dir"; then
    TY_IS_HYBRID_RD=1;
    ty_print "- Hybrid recovery vendor_boot detected: preserving recovery ramdisk & updating 6.12 modules/DTB";
  fi;
  ty_check_mixed_slot "$rd_dir";
  if [ "$TY_ROM_STATE" = "unknown" ] && [ "$TY_IPA_STOCK" = "-1" ] && ! printf '%s' "$old_cl" | grep -qE '(^|[[:space:]])ipam\.uapi_stock=[01]([[:space:]]|$)'; then
    if [ "$TY_RD_KIND" = "stock" ]; then
      TY_IPA_STOCK="-1";
      TY_IPA_REASON="auto: stock vendor_boot ramdisk (kernel auto-detect)";
      ty_print "- ROM & IPA UAPI: $TY_IPA_REASON";
    elif [ "$TY_RD_KIND" = "hybrid" ]; then
      TY_IPA_STOCK="-1";
      TY_IPA_REASON="auto: hybrid recovery ramdisk (kernel auto-detect)";
      ty_print "- ROM & IPA UAPI: $TY_IPA_REASON";
    elif [ "$TY_RD_KIND" = "custom" ]; then
      TY_IPA_STOCK="0";
      TY_IPA_REASON="0: inferred from custom vendor_boot ramdisk";
      ty_print "- ROM & IPA UAPI: $TY_IPA_REASON";
    fi;
  fi;
  if [ "$TY_AUDIO_STOCK" = "-1" ] && ! printf '%s' "$old_cl" | grep -qE '(^|[[:space:]])machine_dlkm\.fe_num_stock=[01]([[:space:]]|$)'; then
    TY_AUDIO_STOCK="1";
    TY_AUDIO_REASON="1: default taoyao FE map (vendor_boot fallback)";
    ty_print "- Audio FE PCM map: $TY_AUDIO_REASON";
  fi;
  if [ "$TY_DISPFEAT" = "keep" ]; then
    if [ "$TY_RD_KIND" = "stock" ]; then
      TY_DISPFEAT="1";
    elif [ "$TY_RD_KIND" = "custom" ]; then
      TY_DISPFEAT="0";
    fi;
  fi;

  # Clean stale 6.12 module directories, stray flat files, and dead 5.4 .ko payloads
  # (full stock vendor_boot.img is backed up before flashing; keep the empty 5.4-gki
  # directory marker so subsequent 6.12 installs still identify a stock ramdisk.)
  rm -rf "$rd_dir/lib/modules/6.12"* "$rd_dir/first_stage_ramdisk/lib/modules/6.12"* 2>/dev/null || true;
  rm -f "$rd_dir/lib/modules/"*.ko "$rd_dir/lib/modules/modules."* \
        "$rd_dir/first_stage_ramdisk/lib/modules/"*.ko "$rd_dir/first_stage_ramdisk/lib/modules/modules."* 2>/dev/null || true;
  for _gki in "$rd_dir/lib/modules/5.4-gki" "$rd_dir/first_stage_ramdisk/lib/modules/5.4-gki"; do
    if [ -d "$_gki" ]; then
      rm -f "$_gki/"*.ko "$_gki/modules."* 2>/dev/null || true;
      : > "$_gki/.taoyao-stock-ramdisk";
    fi;
  done;

  mkdir -p "$rd_dir/lib/modules/$TY_KREL";
  cp -f "$AKHOME/vmods/"*.ko "$rd_dir/lib/modules/$TY_KREL/" || ty_abort_clean "!! Failed to stage kernel modules.";
  for f in modules.load modules.load.recovery modules.load.charger modules.dep modules.alias modules.softdep modules.builtin modules.builtin.modinfo; do
    [ -f "$AKHOME/vmods/$f" ] && cp -f "$AKHOME/vmods/$f" "$rd_dir/lib/modules/$TY_KREL/$f";
  done;
  : > "$rd_dir/lib/modules/$TY_KREL/modules.options";
  case "$TY_IPA_STOCK" in
    0|1)
      printf 'options ipam uapi_stock=%s\n' "$TY_IPA_STOCK" >> "$rd_dir/lib/modules/$TY_KREL/modules.options";
      ;;
  esac;
  case "$TY_AUDIO_STOCK" in
    0|1)
      printf 'options machine_dlkm fe_num_stock=%s\n' "$TY_AUDIO_STOCK" >> "$rd_dir/lib/modules/$TY_KREL/modules.options";
      ;;
  esac;
  [ -s "$rd_dir/lib/modules/$TY_KREL/modules.options" ] || rm -f "$rd_dir/lib/modules/$TY_KREL/modules.options";
  chmod 0755 "$rd_dir/lib" "$rd_dir/lib/modules" "$rd_dir/lib/modules/$TY_KREL" 2>/dev/null || true;
  chmod 0644 "$rd_dir/lib/modules/$TY_KREL/"* 2>/dev/null || true;
  chown -R 0:0 "$rd_dir/lib/modules/$TY_KREL" 2>/dev/null || true;

  n_ko=$(ls -1 "$rd_dir/lib/modules/$TY_KREL/"*.ko 2>/dev/null | wc -l | tr -d ' ');
  n_load=$(grep -c '\.ko$' "$rd_dir/lib/modules/$TY_KREL/modules.load" 2>/dev/null || echo 0);
  ty_print "- Installing $n_ko modules into lib/modules/$TY_KREL, $n_load in modules.load";

  # Copy touch, speaker amp, and haptic firmware blobs into vendor_boot ramdisk for early probe
  local touch_fw_copied=0;
  if [ -n "${TY_VENDOR_MP:-}" ] && [ -d "$TY_VENDOR_MP/firmware" ]; then
    mkdir -p "$rd_dir/lib/firmware";
    chmod 0755 "$rd_dir/lib" "$rd_dir/lib/firmware" 2>/dev/null || true;
    chown 0:0 "$rd_dir/lib/firmware" 2>/dev/null || true;
    if [ -d "$rd_dir/first_stage_ramdisk" ]; then
      mkdir -p "$rd_dir/first_stage_ramdisk/lib/firmware";
      chmod 0755 "$rd_dir/first_stage_ramdisk/lib" "$rd_dir/first_stage_ramdisk/lib/firmware" 2>/dev/null || true;
      chown 0:0 "$rd_dir/first_stage_ramdisk/lib/firmware" 2>/dev/null || true;
    fi;
    for fw in goodix_firmware_l9.bin goodix_cfg_group_l9.bin focaltech_ts_fw.bin tfa98xx.cnt aw8622x_haptic.bin; do
      if [ -r "$TY_VENDOR_MP/firmware/$fw" ]; then
        cp -f "$TY_VENDOR_MP/firmware/$fw" "$rd_dir/lib/firmware/$fw";
        chmod 0644 "$rd_dir/lib/firmware/$fw" 2>/dev/null || true;
        chown 0:0 "$rd_dir/lib/firmware/$fw" 2>/dev/null || true;
        if [ -d "$rd_dir/first_stage_ramdisk/lib/firmware" ]; then
          cp -f "$TY_VENDOR_MP/firmware/$fw" "$rd_dir/first_stage_ramdisk/lib/firmware/$fw";
          chmod 0644 "$rd_dir/first_stage_ramdisk/lib/firmware/$fw" 2>/dev/null || true;
          chown 0:0 "$rd_dir/first_stage_ramdisk/lib/firmware/$fw" 2>/dev/null || true;
        fi;
        fw_copied=$((fw_copied + 1));
        case "$fw" in
          goodix_*|focaltech_*) touch_fw_copied=$((touch_fw_copied + 1));;
        esac;
      fi;
    done;
  fi;
  if [ "$touch_fw_copied" -eq 0 ] && [ ! -r "$rd_dir/lib/firmware/goodix_firmware_l9.bin" ] && [ ! -r "$rd_dir/lib/firmware/focaltech_ts_fw.bin" ]; then
    ty_print "! Note: Touch firmware could not be copied from /vendor/firmware (relying on sysfs fallback).";
  fi;

  new_cl=$(ty_filter_cmdline vboot "$old_cl");
  ty_write_header_cmdline "$vb_dir/header" "$new_cl" 2047 "vendor_boot" || \
    ty_abort_clean "!! Failed to write vendor_boot$SLOT header cmdline.";
  grep -q 'sysctl\.kernel\.firmware_config\.force_sysfs_fallback=1' "$vb_dir/header" || \
    ty_abort_clean "!! Failed to update vendor_boot$SLOT header cmdline.";

  local cpio_owner="";
  [ "$(id -u 2>/dev/null || echo 1)" -eq 0 ] || cpio_owner="-R 0:0";
  # shellcheck disable=SC2086
  (cd "$rd_dir" && find . ! -name '.' | LC_ALL=C sort | cpio -o -H newc $cpio_owner > "$vb_dir/rd.new.cpio" 2>/dev/null) || \
    ty_abort_clean "!! Failed to repack vendor_boot$SLOT cpio archive.";
  rm -rf "$rd_dir";

  cp -f "$AKHOME/dtb" "$vb_dir/dtb" || ty_abort_clean "!! Failed to stage dtb for vendor_boot$SLOT.";
  if [ "$vb_was_comp" -eq 1 ] && [ -n "$vb_comp" ] && [ "$vb_comp" != "raw" ]; then
    magiskboot compress="$vb_comp" "$vb_dir/rd.new.cpio" "$cpio_target" >/dev/null 2>&1 || \
      ty_abort_clean "!! Failed to compress vendor_boot$SLOT ramdisk ($vb_comp).";
  elif [ "$vb_comp" = "gzip" ]; then
    mv -f "$vb_dir/rd.new.cpio" "$cpio_target" || ty_abort_clean "!! Failed to stage vendor_boot$SLOT ramdisk.";
  else
    cp -f "$vb_dir/rd.new.cpio" "$cpio_target" || ty_abort_clean "!! Failed to stage vendor_boot$SLOT ramdisk.";
  fi;

  (cd "$vb_dir" && PATCHVBMETAFLAG=false magiskboot repack "$raw/vendor_boot.img" "$AKHOME/stage/vendor_boot-new.img" >/dev/null 2>&1) || \
    ty_abort_clean "!! Failed to repack vendor_boot$SLOT image.";
  if [ "$(ty_fsize "$AKHOME/stage/vendor_boot-new.img")" -gt "$SZ_VBOOT" ] && [ "$vb_comp" != "gzip" ]; then
    ty_print "- vendor_boot ($vb_comp) exceeds partition size; switching ramdisk compression to gzip...";
    rm -f "$cpio_target" "$AKHOME/stage/vendor_boot-new.img";
    magiskboot compress=gzip "$vb_dir/rd.new.cpio" "$cpio_target" >/dev/null 2>&1 || \
      ty_abort_clean "!! Failed to compress vendor_boot$SLOT ramdisk (gzip).";
    (cd "$vb_dir" && PATCHVBMETAFLAG=false magiskboot repack "$raw/vendor_boot.img" "$AKHOME/stage/vendor_boot-new.img" >/dev/null 2>&1) || \
      ty_abort_clean "!! Failed to repack vendor_boot$SLOT image (gzip).";
  fi;
  rm -rf "$vb_dir";
  [ -s "$AKHOME/stage/vendor_boot-new.img" ] || ty_abort_clean "!! Repacked vendor_boot-new.img is empty.";
  if [ "$(ty_fsize "$AKHOME/stage/vendor_boot-new.img")" -gt "$SZ_VBOOT" ]; then
    ty_abort_clean "!! Repacked vendor_boot image exceeds vendor_boot$SLOT partition size.";
  fi;

  # 2. Stage and test-repack boot (decompress ramdisk prior to Magisk check)
  (cd "$b_dir" && magiskboot unpack -h "$raw/boot.img" > unpack.info 2>&1) || \
    ty_abort_clean "!! Failed to unpack boot$SLOT.";
  hv=$(sed -n 's/^HEADER_VER[[:space:]]*\[\([0-9]*\)\].*/\1/p' "$b_dir/unpack.info" | head -n 1);
  [ "$hv" = "3" ] || ty_abort_clean "!! boot$SLOT has header version ${hv:-unknown} (expected 3).";
  [ -f "$b_dir/header" ] && [ -s "$b_dir/kernel" ] && [ -s "$b_dir/ramdisk.cpio" ] || \
    ty_abort_clean "!! boot$SLOT unpacked without valid kernel/ramdisk.";

  rm -f "$b_dir/kernel_dtb";
  cp -f "$AKHOME/Image" "$b_dir/kernel" || ty_abort_clean "!! Failed to stage Image for boot$SLOT.";

  local b_comp="" mp_rc=0;
  TY_BOOT_RD_SHA=$(ty_sha256 "$b_dir/ramdisk.cpio");
  cp -f "$b_dir/ramdisk.cpio" "$b_dir/ramdisk.orig";
  b_comp=$(magiskboot decompress "$b_dir/ramdisk.orig" "$b_dir/ramdisk.raw" 2>&1 | sed -n 's/.*\[\(.*\)\].*/\1/p' | head -n 1);
  if [ ! -s "$b_dir/ramdisk.raw" ]; then
    cp -f "$b_dir/ramdisk.orig" "$b_dir/ramdisk.raw";
    b_comp="raw";
  fi;

  (cd "$b_dir" && magiskboot cpio ramdisk.raw test >/dev/null 2>&1);
  mp_rc=$?;
  if [ $((mp_rc & 7)) -eq 1 ]; then
    ty_print "- Magisk ramdisk detected on boot$SLOT: preserving Magisk configuration";
    # KernelSU (and SukiSU) kernels carry the ksud path
    if strings "$AKHOME/Image" 2>/dev/null | grep -Fq '/data/adb/ksud'; then
      ty_print "! WARNING: this kernel has SukiSU (KernelSU) built in, and Magisk" \
        "! stays in boot$SLOT: two root managers at once can break root or boot." \
        "! With Magisk or APatch flash the -noksu zip instead.";
      ty_meta "taoyao-warning: ksu-over-magisk";
    fi;
    (cd "$b_dir" && magiskboot cpio ramdisk.raw "extract .backup/.magisk .magisk" >/dev/null 2>&1) || true;
    magiskboot hexpatch "$b_dir/kernel" 736B69705F696E697472616D6673 77616E745F696E697472616D6673 >/dev/null 2>&1 || true;
  fi;
  rm -f "$b_dir/ramdisk.raw";
  mv -f "$b_dir/ramdisk.orig" "$b_dir/ramdisk.cpio";

  old_cl=$(sed -n 's/^cmdline=//p' "$b_dir/header" | head -n 1);
  new_cl=$(ty_filter_cmdline boot "$old_cl");
  ty_write_header_cmdline "$b_dir/header" "$new_cl" 1535 "boot" || \
    ty_abort_clean "!! Failed to write boot$SLOT header cmdline.";

  (
    cd "$b_dir" || exit 1;
    if [ -f .magisk ]; then
      # shellcheck disable=SC2046
      export $(grep -E '^(KEEPVERITY|KEEPFORCEENCRYPT|PATCHVBMETAFLAG|RECOVERYMODE|SHA1|RANDOMSEED)=' .magisk 2>/dev/null);
    fi;
    [ -n "${PATCHVBMETAFLAG:-}" ] || export PATCHVBMETAFLAG=false;
    magiskboot repack "$raw/boot.img" "$AKHOME/stage/boot-new.img" >/dev/null 2>&1;
  ) || ty_abort_clean "!! Failed to repack boot$SLOT image.";

  [ -s "$AKHOME/stage/boot-new.img" ] || ty_abort_clean "!! Repacked boot-new.img is empty.";
  if [ "$(ty_fsize "$AKHOME/stage/boot-new.img")" -gt "$SZ_BOOT" ]; then
    ty_abort_clean "!! Repacked boot image exceeds boot$SLOT partition size.";
  fi;
  if [ "$(ty_fsize "$AKHOME/dtbo.img")" -gt "$SZ_DTBO" ]; then
    ty_abort_clean "!! dtbo.img exceeds dtbo$SLOT partition size.";
  fi;
  cp -f "$AKHOME/dtbo.img" "$AKHOME/stage/dtbo-new.img";
  rm -rf "$b_dir";
}

ty_saved_kernel_of_raw() {
  local raw_boot="$1" kver="";
  kver=$(strings "$raw_boot" 2>/dev/null | sed -n 's/^Linux version \([^ ]*\) .*/\1/p' | head -n 1);
  if [ -z "$kver" ]; then
    local td="$AKHOME/stage/kprobe";
    mkdir -p "$td";
    if (cd "$td" && magiskboot unpack "$raw_boot" >/dev/null 2>&1); then
      magiskboot decompress "$td/kernel" "$td/k.raw" >/dev/null 2>&1 || cp -f "$td/kernel" "$td/k.raw" 2>/dev/null || true;
      kver=$(strings "$td/k.raw" 2>/dev/null | sed -n 's/^Linux version \([^ ]*\) .*/\1/p' | head -n 1);
    fi;
    rm -rf "$td";
  fi;
  printf '%s' "${kver:-unknown}";
}

ty_is_disk_store() {
  local s="$1" q best="/" fstype="rootfs" x m t y;
  q=$(readlink -f "$s" 2>/dev/null) || return 1;
  [ -n "$q" ] && [ -d "$q" ] || return 1;
  if [ -n "${TY_TEST_MODE:-}" ]; then
    mkdir "$q/.ty-probe-$$" 2>/dev/null && rmdir "$q/.ty-probe-$$" 2>/dev/null && return 0;
    return 1;
  fi;
  while read -r x m t y; do
    case "$q/" in
      "${m%/}"/*)
        if [ "${#m}" -ge "${#best}" ]; then
          best="$m";
          fstype="$t";
        fi;
        ;;
    esac;
  done < /proc/mounts;
  case "$fstype" in
    rootfs|tmpfs|ramfs) return 1;;
  esac;
  [ "$best" != "/" ] || return 1;
  mkdir "$q/.ty-probe-$$" 2>/dev/null && rmdir "$q/.ty-probe-$$" 2>/dev/null
}

ty_backup_matches() {
  local d="$1" hb="$2" hvb="$3" hdt="$4" sb sv sd;
  [ -f "$d/SHA256SUMS" ] && [ -f "$d/info.txt" ] || return 1;
  sb=$(awk '$2 == "boot.img" || $2 == "*boot.img" { print $1; exit }' "$d/SHA256SUMS" 2>/dev/null);
  sv=$(awk '$2 == "vendor_boot.img" || $2 == "*vendor_boot.img" { print $1; exit }' "$d/SHA256SUMS" 2>/dev/null);
  sd=$(awk '$2 == "dtbo.img" || $2 == "*dtbo.img" { print $1; exit }' "$d/SHA256SUMS" 2>/dev/null);
  [ "$sb" = "$hb" ] && [ "$sv" = "$hvb" ] && [ "$sd" = "$hdt" ] || return 1;
  for p in boot.img vendor_boot.img dtbo.img; do
    [ -s "$d/$p" ] || return 1;
  done;
  [ "$(ty_sha256 "$d/boot.img")" = "$hb" ] && \
  [ "$(ty_sha256 "$d/vendor_boot.img")" = "$hvb" ] && \
  [ "$(ty_sha256 "$d/dtbo.img")" = "$hdt" ]
}

# Pure-POSIX shell PKZIP writer: gzip -n emits 10-byte RFC1952 header + raw
# deflate stream + 8-byte trailer (CRC32 LE + ISIZE LE). Uses printf '%b' octal
# escapes and raw CRC32 byte splicing so NUL bytes and CRCs are 100% identical
# across Android mksh (/system/bin/sh), bash, dash, and busybox ash without awk.
ty_le16() {
  local v="$1" s;
  s=$(printf '\\0%03o\\0%03o' $((v & 255)) $(((v >> 8) & 255)));
  printf '%b' "$s";
}

ty_le32() {
  local v="$1" s;
  s=$(printf '\\0%03o\\0%03o\\0%03o\\0%03o' \
    $((v & 255)) $(((v >> 8) & 255)) $(((v >> 16) & 255)) $(((v >> 24) & 255)));
  printf '%b' "$s";
}

ty_pkzip_build() {
  local stage="$1" outzip="$2" cd_bin="$1/.cd.bin" gz_tmp="$1/.gz.tmp" crc_tmp="$1/.crc.tmp";
  shift 2;
  rm -f "$outzip" "$cd_bin" "$gz_tmp" "$crc_tmp";
  : > "$outzip";
  : > "$cd_bin";
  local offset=0 count=0 entry src usz gsz csz nlen;
  for entry in "$@"; do
    src="$stage/$entry";
    [ -f "$src" ] || return 1;
    usz=$(ty_fsize "$src");
    gzip -1 -n -c < "$src" > "$gz_tmp" || return 1;
    gsz=$(ty_fsize "$gz_tmp");
    csz=$((gsz - 18));
    [ "$csz" -ge 0 ] || return 1;
    # Last 8 bytes of gzip: 4 bytes CRC32 (little-endian) + 4 bytes ISIZE.
    tail -c 8 "$gz_tmp" | head -c 4 > "$crc_tmp" || return 1;
    [ "$(ty_fsize "$crc_tmp")" -eq 4 ] || return 1;
    nlen=${#entry};
    # Emit 30-byte Local File Header + filename
    {
      printf '%b' 'PK\0003\0004';
      ty_le16 20; ty_le16 0; ty_le16 8; ty_le16 0; ty_le16 33;
      cat "$crc_tmp";
      ty_le32 "$csz"; ty_le32 "$usz"; ty_le16 "$nlen"; ty_le16 0;
      printf '%s' "$entry";
    } >> "$outzip" || return 1;
    # Append raw deflate payload (bytes 11 .. gsz-8)
    tail -c +11 "$gz_tmp" | head -c "$csz" >> "$outzip" || return 1;
    # Append 46-byte Central Directory Header + filename
    {
      printf '%b' 'PK\0001\0002';
      ty_le16 20; ty_le16 20; ty_le16 0; ty_le16 8; ty_le16 0; ty_le16 33;
      cat "$crc_tmp";
      ty_le32 "$csz"; ty_le32 "$usz"; ty_le16 "$nlen"; ty_le16 0; ty_le16 0;
      ty_le16 0; ty_le16 0; ty_le32 0; ty_le32 "$offset";
      printf '%s' "$entry";
    } >> "$cd_bin" || return 1;
    offset=$((offset + 30 + nlen + csz));
    count=$((count + 1));
    rm -f "$gz_tmp" "$crc_tmp";
  done;
  local cd_sz;
  cd_sz=$(ty_fsize "$cd_bin");
  cat "$cd_bin" >> "$outzip" || return 1;
  rm -f "$cd_bin";
  {
    printf '%b' 'PK\0005\0006';
    ty_le16 0; ty_le16 0; ty_le16 "$count"; ty_le16 "$count";
    ty_le32 "$cd_sz"; ty_le32 "$offset"; ty_le16 0;
  } >> "$outzip" || return 1;
  return 0;
}

ty_make_restore_zip() {
  local bdir="$1" bname="$2" rstage="$AKHOME/stage/rz" rzip rz_sha free_mb;
  rzip="$bdir/taoyao-restore-${bname}.zip";
  free_mb=$(ty_free_mb "$bdir");
  if [ -n "$free_mb" ] && [ "$free_mb" -lt 160 ] && [ -z "${TY_TEST_MODE:-}" ]; then
    return 0;
  fi;
  rm -rf "$rstage";
  mkdir -p "$rstage/META-INF/com/google/android" "$rstage/tools" || return 1;
  cp -f "$AKHOME/restore/update-binary" "$rstage/META-INF/com/google/android/update-binary" || return 1;
  printf '# dummy file; update-binary is a shell script\n' > "$rstage/META-INF/com/google/android/updater-script";
  cp -f "$AKHOME/restore/restore.sh" "$rstage/restore.sh" || return 1;
  cp -f "$AKHOME/LICENSE" "$rstage/LICENSE" || return 1;
  cp -f "$BIN/busybox" "$rstage/tools/busybox" || return 1;
  cp -f "$BIN/magiskboot" "$rstage/tools/magiskboot" || return 1;
  {
    echo "device=taoyao";
    for k in slot kernel date fingerprint boot_ramdisk replaced_by; do
      v=$(sed -n "s/^${k}=//p" "$bdir/info.txt" | head -n 1);
      echo "${k}=${v}";
    done;
    for p in boot vendor_boot dtbo; do
      echo "${p}.size=$(ty_fsize "$bdir/${p}.img")";
    done;
  } > "$rstage/restore.prop";

  for f in SHA256SUMS boot.img vendor_boot.img dtbo.img; do
    ln -s "$bdir/$f" "$rstage/$f" 2>/dev/null || cp -f "$bdir/$f" "$rstage/$f" || { rm -rf "$rstage"; return 1; };
  done;

  if ! ty_pkzip_build "$rstage" "$rzip" \
    META-INF/com/google/android/update-binary \
    META-INF/com/google/android/updater-script \
    restore.sh restore.prop LICENSE \
    tools/busybox tools/magiskboot \
    SHA256SUMS boot.img vendor_boot.img dtbo.img; then
    rm -rf "$rstage" "$rzip";
    return 1;
  fi;
  rm -rf "$rstage";
  rz_sha=$(ty_sha256 "$rzip");
  printf '%s  %s\n' "$rz_sha" "${rzip##*/}" > "$rzip.sha256";
  printf 'restore zip (recovery: adb sideload; or a flasher app): %s\n' "${rzip##*/}" >> "$bdir/info.txt";
  return 0;
}

# ty_pstore_to_ram <dir>: copy the pstore records of the last boot to
# <dir>/taoyao-pstore, readable without root (adb pull from recovery)
ty_pstore_to_ram() {
  [ -z "${TY_TEST_MODE:-}" ] && [ -d /sys/fs/pstore ] && \
    [ -n "$(ls -A /sys/fs/pstore 2>/dev/null)" ] || return 0;
  [ -d "$1" ] && [ -w "$1" ] || return 0;
  mkdir -p "$1/taoyao-pstore" 2>/dev/null && \
    cp -rf /sys/fs/pstore/* "$1/taoyao-pstore/" 2>/dev/null && \
    chmod 0755 "$1/taoyao-pstore" 2>/dev/null && \
    chmod 0644 "$1/taoyao-pstore/"* 2>/dev/null || true;
  return 0;
}

ty_pstore_ram_note() {
  if [ -d "$1/taoyao-pstore" ] && [ -n "$(ls -A "$1/taoyao-pstore" 2>/dev/null)" ]; then
    ty_print "- pstore logs exported to RAM: $1/taoyao-pstore (adb pull $1/taoyao-pstore)";
  fi;
  return 0;
}

# ty_pstore_to_disk <backup root>: keep a copy as <backup root>/pstore-<stamp>
ty_pstore_to_disk() {
  [ -z "${TY_TEST_MODE:-}" ] && [ -d /sys/fs/pstore ] && \
    [ -n "$(ls -A /sys/fs/pstore 2>/dev/null)" ] || return 0;
  mkdir -p "$1/pstore-$TY_STAMP" 2>/dev/null && \
    cp -rf /sys/fs/pstore/* "$1/pstore-$TY_STAMP/" 2>/dev/null && \
    chmod 0644 "$1/pstore-$TY_STAMP/"* 2>/dev/null && \
    ty_print "- pstore logs of the last boot: $1/pstore-$TY_STAMP";
  return 0;
}

ty_backup() {
  local raw="$AKHOME/stage/raw" hb hvb hdt saved_k store_list s d found="" disk_store="";
  local bname="${TY_STAMP}${SLOT}" bdir free_mb utc_str;

  hb=$(ty_sha256 "$raw/boot.img");
  hvb=$(ty_sha256 "$raw/vendor_boot.img");
  hdt=$(ty_sha256 "$raw/dtbo.img");

  if [ -n "${TY_TEST_STORES:-}" ]; then
    store_list="$TY_TEST_STORES";
  else
    store_list="$TY_STORES";
    case "$AKHOME" in
      */ak) store_list="$store_list ${AKHOME%/ak}";;
    esac;
    if [ -n "${ZIPFILE:-}" ]; then
      local zdir;
      zdir=$(dirname "$ZIPFILE" 2>/dev/null || true);
      case "$zdir" in
        ''|*[[:space:]]*|/tmp*|/dev*|/sideload*) ;;
        *) store_list="$store_list $zdir";;
      esac;
    fi;
  fi;

  local ram_tmp="${TY_RAM_TMP:-}";
  if [ -z "$ram_tmp" ]; then
    for _td in /tmp /dev/tmp /data/local/tmp; do
      if [ -d "$_td" ] && [ -w "$_td" ]; then
        ram_tmp="$_td";
        break;
      fi;
    done;
    ram_tmp="${ram_tmp:-/tmp}";
  fi;

  # pstore of the last boot first: a backup found below returns early, and a
  # retried install after a failed boot then kept no copy of it
  ty_pstore_to_ram "$ram_tmp";

  # 1. Check persistent stores and /tmp for an existing valid backup matching live slot hashes
  for s in $store_list "$ram_tmp"; do
    [ -d "$s/$TY_BACKUPNAME" ] || continue;
    for d in "$s/$TY_BACKUPNAME/"*"$SLOT"; do
      [ -d "$d" ] || continue;
      if ty_backup_matches "$d" "$hb" "$hvb" "$hdt"; then
        found=$(readlink -f "$d" 2>/dev/null || printf '%s' "$d");
        break 2;
      fi;
    done;
  done;

  if [ -n "$found" ]; then
    TY_BDIR="$found";
    rm -rf "$raw";
    ty_print "- Backup of slot $SLOT (already there): $TY_BDIR";
    ty_meta "taoyao-backup: $TY_BDIR";
    case "$found" in
      "$ram_tmp"/*) ty_pstore_ram_note "$ram_tmp";;
      *) ty_pstore_to_disk "${found%/*}";;
    esac;
    return 0;
  fi;

  # 2. Pick a writable persistent disk store with enough space
  for s in $store_list; do
    if ty_is_disk_store "$s"; then
      free_mb=$(ty_free_mb "$s");
      if [ -n "$free_mb" ] && [ "$free_mb" -ge "$TY_MIN_STORE_MB" ]; then
        disk_store="$s";
        break;
      fi;
    fi;
  done;

  saved_k=$(ty_saved_kernel_of_raw "$raw/boot.img");
  utc_str=$(date -u "+%Y-%m-%d %H:%M:%S" 2>/dev/null || date "+%Y-%m-%d %H:%M:%S");

  if [ -n "$disk_store" ]; then
    bdir="$disk_store/$TY_BACKUPNAME/$bname";
    mkdir -p "$bdir" || ty_abort_clean "!! No room for the backup of slot $SLOT in $disk_store.";
    for p in boot.img vendor_boot.img dtbo.img; do
      mv -f "$raw/$p" "$bdir/$p" 2>/dev/null || cp -f "$raw/$p" "$bdir/$p" || \
        { rm -rf "$bdir"; ty_abort_clean "!! No room for the backup of slot $SLOT in $disk_store."; };
    done;
    rm -rf "$raw";
    # Save non-empty pstore logs alongside backup if present
    ty_pstore_to_disk "$disk_store/$TY_BACKUPNAME";
  else
    # Recovery pass 1 of 2: /data is encrypted/unmounted -> save into /tmp RAM backup
    [ -d "$ram_tmp" ] && [ -w "$ram_tmp" ] || ty_abort_clean "!! No room for the backup of slot $SLOT (storage is unavailable).";
    ty_pstore_ram_note "$ram_tmp";
    bdir="$ram_tmp/$TY_BACKUPNAME/$bname";
    mkdir -p "$bdir" || ty_abort_clean "!! No room for the backup of slot $SLOT in $ram_tmp.";
    for p in boot.img vendor_boot.img dtbo.img; do
      mv -f "$raw/$p" "$bdir/$p" || \
        { rm -rf "$bdir"; ty_abort_clean "!! No room for the backup of slot $SLOT in $ram_tmp."; };
    done;
    rm -rf "$raw";
  fi;

  {
    printf '%s  boot.img\n' "$hb";
    printf '%s  vendor_boot.img\n' "$hvb";
    printf '%s  dtbo.img\n' "$hdt";
  } > "$bdir/SHA256SUMS";

  if [ "$(ty_sha256 "$bdir/boot.img")" != "$hb" ] || \
     [ "$(ty_sha256 "$bdir/vendor_boot.img")" != "$hvb" ] || \
     [ "$(ty_sha256 "$bdir/dtbo.img")" != "$hdt" ]; then
    rm -rf "$bdir";
    ty_abort_clean "!! Saved backup images failed SHA-256 verification.";
  fi;

  {
    echo "slot=$SLOT";
    echo "kernel=$saved_k";
    echo "date=$utc_str UTC";
    echo "fingerprint=$TY_ROM_FPR";
    echo "rom_build_utc=$TY_ROM_UTC";
    echo "rom_build_date=$TY_ROM_DATE";
    echo "rom_build_inc=$TY_ROM_INC";
    echo "rom_version=$TY_ROM_VER";
    echo "rom_build_from=$TY_ROM_FROM";
    echo "boot_ramdisk=$TY_BOOT_RD_SHA";
    echo "ipa_uapi_stock_reason=$TY_IPA_REASON";
    echo "audio_fe_num_stock_reason=$TY_AUDIO_REASON";
    echo "replaced_by=$TY_KREL";
    echo "restore (fastboot, bootloader mode, from this folder):";
    echo "  fastboot flash boot$SLOT boot.img";
    echo "  fastboot flash vendor_boot$SLOT vendor_boot.img";
    echo "  fastboot flash dtbo$SLOT dtbo.img";
  } > "$bdir/info.txt";

  ty_print "- Making the restore zip...";
  ty_make_restore_zip "$bdir" "$bname" || true;
  sync;

  TY_BDIR="$bdir";
  ty_print "- Backup of slot $SLOT: $TY_BDIR";
  ty_meta "taoyao-backup: $TY_BDIR";

  if [ -z "$disk_store" ]; then
    ty_print "!! The backup is only in RAM: $TY_BDIR";
    ty_print "!! Copy them to the PC before rebooting or flashing again:";
    ty_print "!!   PC: adb pull $TY_BDIR";
    ty_print "NOT INSTALLED YET - step 1 of 2 (flash this zip a second time to write)";
    ty_meta "taoyao-result: step1";
    ty_sync_bdir_log;
    ty_cleanup;
    exit 0;
  fi;
  return 0;
}

ty_write_verify() {
  local src="$1" dev="$2" sz want got;
  sz=$(ty_fsize "$src");
  want=$(ty_sha256 "$src");
  [ -n "$sz" ] && [ "$sz" -gt 0 ] && [ ${#want} -eq 64 ] || return 1;
  blockdev --setrw "$dev" 2>/dev/null || true;
  dd if="$src" of="$dev" bs=1048576 conv=notrunc,fsync 2>/dev/null || return 1;
  blockdev --flushbufs "$dev" 2>/dev/null || true;
  sync;
  got=$(head -c "$sz" "$dev" 2>/dev/null | sha256sum 2>/dev/null | awk '{ print $1 }');
  [ "$got" = "$want" ]
}

ty_rollback() {
  local ok=1 p dev sz want got;
  ty_print "- Writing the original images back to slot $SLOT";
  for p in vendor_boot boot dtbo; do
    case "$p" in
      vendor_boot) dev="$DEV_VBOOT";;
      boot) dev="$DEV_BOOT";;
      dtbo) dev="$DEV_DTBO";;
    esac;
    sz=$(ty_fsize "$TY_BDIR/${p}.img");
    want=$(awk -v n="${p}.img" '$2 == n || $2 == "*" n { print $1; exit }' "$TY_BDIR/SHA256SUMS" 2>/dev/null);
    [ -n "$sz" ] && [ "$sz" -gt 0 ] && [ ${#want} -eq 64 ] || { ok=0; continue; };
    blockdev --setrw "$dev" 2>/dev/null || true;
    if ! dd if="$TY_BDIR/${p}.img" of="$dev" bs=1048576 conv=notrunc,fsync 2>/dev/null; then
      ok=0;
      continue;
    fi;
    blockdev --flushbufs "$dev" 2>/dev/null || true;
    sync;
    got=$(head -c "$sz" "$dev" 2>/dev/null | sha256sum 2>/dev/null | awk '{ print $1 }');
    [ "$got" = "$want" ] || ok=0;
  done;
  if [ "$ok" -eq 1 ]; then
    ty_print "Slot $SLOT is as it was before this zip." "Aborting...";
    ty_meta "taoyao-result: abort-restored";
  else
    ty_print "!! SLOT $SLOT IS NOW HALF 6.12 AND WILL NOT BOOT — restore from $TY_BDIR via fastboot!";
    ty_meta "taoyao-result: abort-dirty";
  fi;
  ty_sync_bdir_log;
  ty_cleanup;
  exit 1;
}

ty_write_slot() {
  ty_print "- Writing vendor_boot$SLOT...";
  if ! ty_write_verify "$AKHOME/stage/vendor_boot-new.img" "$DEV_VBOOT"; then
    ty_print "!! Write or SHA-256 readback failed on vendor_boot$SLOT!";
    ty_rollback;
  fi;

  ty_print "- Writing boot$SLOT...";
  if ! ty_write_verify "$AKHOME/stage/boot-new.img" "$DEV_BOOT"; then
    ty_print "!! Write or SHA-256 readback failed on boot$SLOT!";
    ty_rollback;
  fi;

  ty_print "- Writing dtbo$SLOT...";
  if ! ty_write_verify "$AKHOME/stage/dtbo-new.img" "$DEV_DTBO"; then
    ty_print "!! Write or SHA-256 readback failed on dtbo$SLOT!";
    ty_rollback;
  fi;

  ty_print "Done: boot${SLOT}, vendor_boot${SLOT} and dtbo${SLOT} written and read back.";
  ty_meta "taoyao-result: done";
  ty_sync_bdir_log;
  ty_cleanup;
}

ty_main() {
  trap 'ty_cleanup; exit 130' INT TERM;
  ty_init;
  ty_check_device;
  ty_check_bootloader;
  ty_check_payload;
  ty_locate_partitions;
  ty_slotflags;
  ty_detect_rom;
  ty_stage_images;
  ty_backup;
  ty_write_slot;
}
