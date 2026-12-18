### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers

### AnyKernel setup
# global properties
properties() { '
kernel.string=CIP Kernel by RanggaWbp
do.devicecheck=1
do.modules=0
do.systemless=1
do.cleanup=1
do.cleanuponabort=0
device.name1=@DEVICE@
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties


### AnyKernel install
## boot files attributes
boot_attributes() {
set_perm_recursive 0 0 755 644 $RAMDISK/*;
set_perm_recursive 0 0 750 750 $RAMDISK/init* $RAMDISK/sbin;
} # end attributes

# boot shell variables
BLOCK=/dev/block/bootdevice/by-name/boot;
IS_SLOT_DEVICE=auto;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=auto;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh;

### Flash-time CPU variant pick (zip carries stock + OC images)
## 5s window: VolUp = OC (2.46 GHz), VolDown/no key = stock (default).
## ponytail: getevent comes from the recovery (/system/bin, /sbin or PATH);
## if none exists the pick silently falls back to stock.
pick_variant() {
local ev="" line sel=stock t=0;
for ev in /system/bin/getevent /sbin/getevent; do
[ -x "$ev" ] && break || ev="";
done;
[ "$ev" ] || ev=$(command -v getevent 2>/dev/null);
ui_print " ";
ui_print " Select CPU variant:";
ui_print "  VOLUME UP   = OC (2.46 GHz)";
ui_print "  VOLUME DOWN = stock (default)";
ui_print "  no key 5s   = stock";
if [ "$ev" ]; then
while [ "$t" -lt 5 ]; do
line=$(timeout 1 "$ev" -l 2>/dev/null | grep -m1 -E 'KEY_VOLUME(UP|DOWN)' || true);
case "$line" in
*KEY_VOLUMEUP*DOWN*) sel=oc; break ;;
*KEY_VOLUMEDOWN*DOWN*) sel=stock; break ;;
esac;
t=$((t + 1));
done;
fi;
ui_print " Selected: $sel";
echo "$sel";
}
if [ -f "$AKHOME/Image.gz-dtb-oc" ]; then
SEL=$(pick_variant);
case "$SEL" in
  oc) mv -f "$AKHOME/Image.gz-dtb-oc" "$AKHOME/Image.gz-dtb" ;;
  *)  rm -f "$AKHOME/Image.gz-dtb-oc" ;;
esac;
fi;

# boot install
dump_boot;
write_boot;
## end boot install
