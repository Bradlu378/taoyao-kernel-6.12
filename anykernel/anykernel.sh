# SPDX-License-Identifier: GPL-2.0-only
### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers
## Xiaomi 12 Lite (taoyao) Linux 6.12 Installer

properties() { '
kernel.string=Xiaomi 12 Lite (taoyao) Linux 6.12
do.devicecheck=0
do.modules=0
do.systemless=0
do.cleanup=1
do.cleanuponabort=0
device.name1=taoyao
device.name2=taoyao_global
device.name3=taoyao_id
device.name4=taoyao_eea
device.name5=taoyao_ru
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; }

BLOCK=/dev/null;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;
NO_BLOCK_DISPLAY=1;

# Prevent ak3-core.sh setup_ak from moving Image and dtb into split subfolders;
# tools/ty-lib.sh stages and verifies vendor_boot, boot, and dtbo atomically.
[ "$AKHOME" ] || AKHOME=$PWD;
touch "$AKHOME/vendor_v3_setup" "$AKHOME/init_v4_setup";

. tools/ak3-core.sh;
. tools/ty-lib.sh;

ty_main;
