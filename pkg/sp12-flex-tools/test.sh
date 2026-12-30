#!/bin/bash
# Flex Keyboard and touchpad checks for sp12-flex-tools, ported from the
# Surface Pro 11 package tests. Bluetooth tools, systemd-run and hidraw are
# stubs, so this runs anywhere without root: bash pkg/sp12-flex-tools/test.sh

set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
u="$root/userspace"
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT

fail() {
  echo "not ok - $1" >&2
  exit 1
}

bin="$scratch/bin"
mkdir -p "$bin"

# Flex Keyboard: pair on attach when there is no working bond, reconnect on
# detach. bluetoothctl, btmgmt and the pairing tool are stubs that record what
# they were asked to do.
cat >"$bin/bluetoothctl" <<'STUB'
#!/bin/bash
case $1 in
  show) printf '\tPowered: yes\n' ;;
  info)
    [[ -e $BT_STATE/paired ]] || exit 1
    printf '\tPaired: yes\n\tBonded: yes\n'
    if [[ -e $BT_STATE/connected ]]; then printf '\tConnected: yes\n'; else printf '\tConnected: no\n'; fi
    ;;
  connect) echo "connect $2" >>"$BT_STATE/log"; [[ ! -e $BT_STATE/connectable ]] || : >"$BT_STATE/connected" ;;
  remove) echo "remove $2" >>"$BT_STATE/log"; rm -f "$BT_STATE/paired" "$BT_STATE/connected" ;;
  *) echo "$*" >>"$BT_STATE/log" ;;
esac
STUB
cat >"$bin/btmgmt" <<'STUB'
#!/bin/bash
if [[ $1 == info ]]; then
  settings='powered ssp br/edr le secure-conn ll-privacy'
  # privacy-later holds "<checks before privacy comes on> <privacy value then>".
  if [[ -e $BT_STATE/privacy-later ]]; then
    read -r after hold <"$BT_STATE/privacy-later"
    if (( after > 0 )); then echo "$((after - 1)) $hold" >"$BT_STATE/privacy-later"
    else rm -f "$BT_STATE/privacy-later"; echo "$hold" >"$BT_STATE/privacy"
    fi
  fi
  # privacy-cycle counts checks; every third of the first 200 sees privacy on.
  if [[ -e $BT_STATE/privacy-cycle ]]; then
    c=$(( $(<"$BT_STATE/privacy-cycle") + 1 )); echo "$c" >"$BT_STATE/privacy-cycle"
    (( c <= 200 && c % 3 == 0 )) && settings+=' privacy'
  fi
  # privacy holds "on", or how many more checks see it on before it goes off.
  if [[ -e $BT_STATE/privacy ]]; then
    left=$(<"$BT_STATE/privacy")
    if [[ $left == on ]]; then settings+=' privacy'
    elif (( left > 0 )); then echo $((left - 1)) >"$BT_STATE/privacy"; settings+=' privacy'
    fi
  fi
  printf 'hci0:\tPrimary controller\n\tcurrent settings: %s \n' "$settings"
  exit 0
fi
echo "btmgmt $*" >>"$BT_STATE/log"
STUB
cat >"$bin/logger" <<'STUB'
#!/bin/bash
STUB
cat >"$bin/fake-flex-pair" <<'STUB'
#!/bin/bash
echo "pair $*" >>"$BT_STATE/log"
[[ ${PAIR_FAILS:-} ]] && exit 1
: >"$BT_STATE/paired"; : >"$BT_STATE/connected"
STUB
chmod +x "$bin/bluetoothctl" "$bin/btmgmt" "$bin/logger" "$bin/fake-flex-pair"

keyboard=C6:00:11:22:33:44
flex_reset() {
  rm -rf "$scratch/bt" "$scratch/run" "$scratch/hid"
  mkdir -p "$scratch/bt" "$scratch/run" "$scratch/hid"
  : >"$scratch/bt/log"
}
flex_attach() { mkdir -p "$scratch/hid/0019:045E:0C8B.0002" "$scratch/hid/0019:045E:0C8F.0001"; }
flex_bond() { echo "$keyboard" >"$scratch/bt/address"; : >"$scratch/bt/paired"; }
flex() { # $1 = script in usr/local/libexec
  PATH="$bin:$PATH" BT_STATE="$scratch/bt" \
    SP12_FLEX_HID_DEVICES="$scratch/hid" SP12_FLEX_ADDRESS_FILE="$scratch/bt/address" \
    SP12_FLEX_RUN_DIR="$scratch/run" SP12_FLEX_PAIR_TOOL="$bin/fake-flex-pair" SP12_FLEX_NO_SLEEP=1 \
    bash "$u/usr/local/libexec/$1" >/dev/null 2>&1 || true
}
flex_did() { grep -qx "$1" "$scratch/bt/log"; }

flex_reset; flex_attach
flex sp12-flex-autopair
flex_did "pair --no-detach" || fail "an attached keyboard with no bond is paired over the wire"

flex_reset; flex_attach; flex_bond; : >"$scratch/bt/connected"
flex sp12-flex-autopair
[[ ! -s $scratch/bt/log ]] || fail "a working bond is left alone"

# The bond would even connect on request: only the marker says it is stale.
flex_reset; flex_attach; flex_bond; : >"$scratch/bt/connectable"; : >"$scratch/run/flex-needs-repair"
flex sp12-flex-autopair
flex_did "remove $keyboard" && flex_did "pair --no-detach" ||
  fail "a bond that failed to reconnect on detach is replaced on the next attach"
[[ ! -e $scratch/run/flex-needs-repair ]] || fail "a successful pair clears the repair marker"

flex_reset; flex_attach; flex_bond
flex sp12-flex-autopair
flex_did "btmgmt power off" && flex_did "remove $keyboard" && flex_did "pair --no-detach" ||
  fail "a bond that will not connect even after a controller reset is replaced"

flex_reset; flex_attach; flex_bond; : >"$scratch/bt/connectable"
flex sp12-flex-autopair
! flex_did "pair --no-detach" || fail "a bond that connects on request is kept"

# While a pen is pairing (sp12-pen-pair), privacy is on and the keyboard
# cannot connect.
flex_reset; flex_attach; flex_bond; echo on >"$scratch/bt/privacy"
flex sp12-flex-autopair
! flex_did "remove $keyboard" && ! flex_did "pair --no-detach" && ! flex_did "btmgmt power off" ||
  fail "a bond is kept, and the radio left alone, while a pen is pairing"

# Once the pairing ends the keyboard may no longer advertise; that is no
# evidence against the bond.
flex_reset; flex_attach; flex_bond; echo 2 >"$scratch/bt/privacy"
flex sp12-flex-autopair
! flex_did "remove $keyboard" && ! flex_did "pair --no-detach" && ! flex_did "btmgmt power off" ||
  fail "a bond that does not connect right after a pen pairing is kept"

flex_reset; flex_attach; echo 2 >"$scratch/bt/privacy"
flex sp12-flex-autopair
flex_did "pair --no-detach" || fail "a keyboard with no bond is paired once a pen pairing ends"

flex_reset; mkdir -p "$scratch/hid/0019:045E:0C8B.0002"
flex sp12-flex-autopair
! flex_did "pair --no-detach" || fail "without the kernel's pairing channel nothing is paired"

flex_reset
flex sp12-flex-autopair
! flex_did "pair --no-detach" || fail "a detached keyboard is not paired"

flex_reset; flex_bond; : >"$scratch/bt/connectable"
flex sp12-flex-bt-autoconnect
flex_did "connect $keyboard" && [[ ! -e $scratch/run/flex-needs-repair ]] ||
  fail "a detached keyboard is connected over Bluetooth"

flex_reset; flex_bond
flex sp12-flex-bt-autoconnect
[[ -e $scratch/run/flex-needs-repair ]] || fail "a detached keyboard that never connects is marked for re-pairing"

flex_reset; flex_bond; echo on >"$scratch/bt/privacy"
flex sp12-flex-bt-autoconnect
! flex_did "connect $keyboard" && [[ ! -e $scratch/run/flex-needs-repair ]] ||
  fail "a keyboard detached while a pen is pairing is not marked for re-pairing"

flex_reset; flex_bond; echo 2 >"$scratch/bt/privacy"
flex sp12-flex-bt-autoconnect
flex_did "connect $keyboard" && [[ ! -e $scratch/run/flex-needs-repair ]] ||
  fail "a keyboard detached during a pen pairing is connected afterwards, and not marked if it stays away"

# A pen pairing that begins between tries is waited out, then the tries resume.
flex_reset; flex_bond; : >"$scratch/bt/connectable"; echo "2 2" >"$scratch/bt/privacy-later"
flex sp12-flex-bt-autoconnect
flex_did "connect $keyboard" ||
  fail "a pen pairing that starts while the keyboard reconnects does not end the reconnect"

flex_reset; flex_bond; echo "2 2" >"$scratch/bt/privacy-later"
flex sp12-flex-bt-autoconnect
flex_did "connect $keyboard" && ! flex_did "btmgmt power off" && [[ ! -e $scratch/run/flex-needs-repair ]] ||
  fail "a keyboard that stays away after a pen pairing mid-reconnect is retried, with the radio left alone, and not marked"

# A pen pairing that begins during the fifth try, just before the controller
# reset, is not cut off by it.
flex_reset; flex_bond; echo "7 on" >"$scratch/bt/privacy-later"
flex sp12-flex-bt-autoconnect
! flex_did "btmgmt power off" || fail "the controller is not reset while a pen is pairing"

# Pen pairings that keep coming do not keep the job running.
flex_reset; flex_bond; echo 0 >"$scratch/bt/privacy-cycle"
flex sp12-flex-bt-autoconnect
(( $(grep -c "^connect $keyboard" "$scratch/bt/log") <= 40 )) ||
  fail "a reconnect gives up after a few pen pairings in a row"

flex_reset; flex_attach; flex_bond
flex sp12-flex-bt-autoconnect
! flex_did "connect $keyboard" || fail "an attached keyboard is not connected over Bluetooth"

for tool in usr/local/bin/sp12-flex-pair usr/local/bin/sp12-pen-pair usr/lib/systemd/system-sleep/sp12-touchpad-mode; do
  python -c 'import ast, sys; ast.parse(open(sys.argv[1]).read())' "$u/$tool" ||
    fail "$tool is valid Python"
done
grep -q 'start sp12-flex-autopair.service' "$u/etc/udev/rules.d/99-sp12-flex-bt.rules" ||
  fail "attaching the keyboard starts sp12-flex-autopair"
grep -q 'start sp12-flex-bt-connect.service' "$u/etc/udev/rules.d/99-sp12-flex-bt.rules" ||
  fail "detaching the keyboard starts sp12-flex-bt-connect"

# Touchpad: after resume a job of its own puts the attached keyboard's touchpad
# back in touchpad mode. systemd-run is a stub that records what it was asked to
# run.
hook="$u/usr/lib/systemd/system-sleep/sp12-touchpad-mode"
cat >"$bin/systemd-run" <<'STUB'
#!/bin/bash
echo "systemd-run $*" >>"$TOUCHPAD_LOG"
STUB
chmod +x "$bin/systemd-run"
touchpad_sleep() {
  : >"$scratch/touchpad.log"
  PATH="$bin:$PATH" TOUCHPAD_LOG="$scratch/touchpad.log" python "$hook" "$@"
}
touchpad_sleep post suspend
grep -q -- "--no-block .*sp12-touchpad-mode check$" "$scratch/touchpad.log" ||
  fail "after resume the touchpad is checked in a job that does not hold up the resume"
touchpad_sleep pre suspend
[[ ! -s $scratch/touchpad.log ]] || fail "the touchpad hook acts only after resume"

# The touchpad's mode and switches, read and written through a fake hidraw node.
touchpad="$scratch/touchpad/0019:045E:0C8D.0005"
mkdir -p "$touchpad/hidraw/hidraw4" "$scratch/drivers/hid-multitouch" "$scratch/dev"
ln -s "$scratch/drivers/hid-multitouch" "$touchpad/driver"
: >"$scratch/dev/hidraw4"
# The touchpad's Device Configuration collection, as the keyboard reports it.
printf '\x05\x0d\x09\x0e\xa1\x01\x85\x84\x09\x22\xa1\x02\x09\x52\x15\x00\x25\x0a\x75\x08\x95\x01\xb1\x02\xc0\x09\x22\xa1\x00\x85\x85\x09\x57\x09\x58\x75\x01\x95\x02\x25\x01\xb1\x02\x95\x06\xb1\x03\xc0\xc0' \
  >"$scratch/config.rdesc"
cp "$scratch/config.rdesc" "$touchpad/report_descriptor"
touchpad_check() { # $1 = Input Mode, $2 = switch report byte, $3 = reply length
  python - "$hook" "$scratch" "$@" <<'EOF'
import sys
hook = {'__name__': 'hook'}
exec(open(sys.argv[1]).read(), hook)
scratch, mode, switches, length = sys.argv[2], int(sys.argv[3], 0), int(sys.argv[4], 0), int(sys.argv[5])
hook['HID'], hook['DEV'] = scratch + '/touchpad', scratch + '/dev'
report = {0x84: mode, 0x85: switches}

class Fcntl:
    def ioctl(self, fd, request, buf):
        nr = request & 0xff
        if nr == 0x07:
            buf[1] = report[buf[0]]
            return length
        print(f'set {buf.hex()}')
        return len(buf)

hook['fcntl'] = Fcntl()
try:
    print(hook['check']('0019:045E:0C8D.0005') or 'left alone')
except OSError as e:
    print(f'error {e}')
EOF
}
[[ $(touchpad_check 3 0x17 2) == "left alone" ]] ||
  fail "a touchpad in touchpad mode with both switches on is left alone"
[[ $(touchpad_check 0 0x17 2) == $'set 8403\nset 8517\nresumed in input mode 0 with switches 0x17, restored touchpad mode' ]] ||
  fail "a touchpad in mouse mode is put back in touchpad mode, keeping the rest of the switch report"
[[ $(touchpad_check 3 0x14 2) == $'set 8403\nset 8517\n'* ]] ||
  fail "a touchpad left with its surface and button switches off gets them back"
[[ $(touchpad_check 0 0x17 1) == "error short reply to feature report 0x84" ]] ||
  fail "a short reply to the mode read changes nothing"
printf '\x05\x0d\x09\x0e\xa1\x01\x85\x84\x09\x22\xa1\x02\x09\x52\x15\x00\x25\x0a\x75\x10' >"$touchpad/report_descriptor"
[[ $(touchpad_check 0 0x17 2) == "left alone" ]] ||
  fail "a touchpad whose configuration reports are laid out differently is left alone"

cp "$scratch/config.rdesc" "$touchpad/report_descriptor"
rm -rf "$touchpad/hidraw/hidraw4"
[[ $(SP12_TOUCHPAD_HID="$scratch/touchpad" SP12_TOUCHPAD_SETTLE=0 SP12_TOUCHPAD_TRIES=1 \
  python "$hook" check 2>&1) == "sp12-touchpad-mode: 0019:045E:0C8D.0005 gave up: IndexError"* ]] ||
  fail "a touchpad that goes away during the check is reported, not a crash"

grep -q 'usr/lib/systemd/system-sleep/sp12-touchpad-mode' "$root/pkg/sp12-flex-tools/PKGBUILD" ||
  fail "the touchpad hook is installed where systemd-sleep runs hooks"

# Power-saver extras: follow the profile, put back exactly what was there.
pt="$scratch/power-tune"
mkdir -p "$pt/bin" "$pt/sys/module/pcie_aspm/parameters" \
  "$pt/sys/bus/pci/devices/0000:00:02.0/power" "$pt/sys/bus/pci/devices/0000:00:14.3/power" \
  "$pt/sys/class/power_supply/BAT1" "$pt/sys/class/power_supply/ADP1"
echo Battery >"$pt/sys/class/power_supply/BAT1/type"
echo Mains >"$pt/sys/class/power_supply/ADP1/type"
cat >"$pt/bin/busctl" <<'STUB'
#!/bin/bash
echo "s \"$(<"$PT/profile")\""
STUB
cat >"$pt/bin/iw" <<'STUB'
#!/bin/bash
case "$*" in
  dev) printf 'phy#0\n\tInterface wlan0\n\t\ttype managed\n' ;;
  "dev wlan0 set power_save "*) echo "$5" >"$PT/wifi" ;;
  "dev wlan0 get power_save") echo "Power save: $(<"$PT/wifi")" ;;
esac
STUB
chmod +x "$pt/bin/"*
pt_reset() {
  echo '[default] performance powersave powersupersave' >"$pt/sys/module/pcie_aspm/parameters/policy"
  echo auto >"$pt/sys/bus/pci/devices/0000:00:02.0/power/control"
  echo on >"$pt/sys/bus/pci/devices/0000:00:14.3/power/control"
  echo 1 >"$pt/sys/class/power_supply/ADP1/online"
  echo off >"$pt/wifi"
  rm -rf "$pt/run" "$pt/conf"
}
pt_run() {
  echo "$1" >"$pt/profile"; shift
  PATH="$pt/bin:$PATH" PT="$pt" SP12_POWER_TUNE_SYS="$pt/sys" SP12_POWER_TUNE_RUN="$pt/run" \
    SP12_POWER_TUNE_CONF="$pt/conf" bash "$u/usr/local/bin/sp12-power-tune" "$@" 2>/dev/null
}
pt_state() {
  echo "$(<"$pt/sys/module/pcie_aspm/parameters/policy") $(<"$pt/sys/bus/pci/devices/0000:00:02.0/power/control")" \
    "$(<"$pt/sys/bus/pci/devices/0000:00:14.3/power/control") wifi=$(<"$pt/wifi")"
}
stock='[default] performance powersave powersupersave auto on wifi=off'

pt_reset; pt_run balanced --apply
[[ $(pt_state) == "$stock" && ! -e $pt/run/applied ]] || fail "balanced on AC leaves everything alone"
echo 0 >"$pt/sys/class/power_supply/ADP1/online"
pt_run balanced --apply
[[ $(pt_state) == "powersupersave auto auto wifi=off" ]] ||
  fail "balanced on battery turns on ASPM and PCI runtime PM without Wi-Fi power save"
pt_run power-saver --apply
[[ $(pt_state) == "powersupersave auto auto wifi=on" ]] ||
  fail "power-saver turns on ASPM powersupersave, runtime PM everywhere and Wi-Fi power save"
pt_run power-saver --apply
pt_run performance --apply
[[ $(pt_state) == "default auto on wifi=off" ]] ||
  fail "leaving power-saver restores the boot settings, not the ones it applied (even after a second apply)"
[[ $(pt_run power-saver) == "Profile: power-saver (battery)"$'\n'"Power-saver extras: not applied"* ]] ||
  fail "the status shows the profile and whether the extras are on"

pt_reset; echo wifi=0 >"$pt/conf"; pt_run power-saver --apply
[[ $(pt_state) == "powersupersave auto auto wifi=off" ]] || fail "wifi=0 leaves Wi-Fi power save alone"
pt_reset; echo pcie=0 >"$pt/conf"; pt_run power-saver --apply
[[ $(pt_state) == "${stock% wifi=off} wifi=on" ]] || fail "pcie=0 leaves ASPM and runtime PM alone"

pt_reset; pt_run power-saver --apply; pt_run power-saver --restore
[[ $(pt_state) == "default auto on wifi=off" && ! -e $pt/run/applied ]] ||
  fail "--restore undoes the extras even in power-saver (service stop)"

for f in "usr/bin/sp12-power-tune" "usr/lib/systemd/system/sp12-power-tune.service" \
  "usr/lib/systemd/system/power-profiles-daemon.service.wants/sp12-power-tune.service" \
  "usr/lib/NetworkManager/dispatcher.d/90-sp12-power-tune" "usr/lib/systemd/system-sleep/sp12-power-tune" \
  "usr/lib/udev/rules.d/70-sp12-power-tune.rules" "usr/lib/systemd/system-sleep/sp12-nfc"; do
  grep -q "$f" "$root/pkg/sp12-flex-tools/PKGBUILD" || fail "the package installs $f"
done

# Omarchy pre-refresh-pacman hook: holds our builds in a freshly written
# pacman.conf, once, replacing older versions of its block.
hold="$u/omarchy/hooks/pre-refresh-pacman.d/sp12-hold-packages"
pc="$scratch/pacman.conf"
want="IgnorePkg = libcamera libcamera-ipa libcamera-tools pipewire-libcamera bluez bluez-libs bluez-utils"
printf '# pacman.conf\n\n[options]\nColor\n\n[core]\nInclude = /etc/pacman.d/mirrorlist\n' >"$pc"
SP12_PACMAN_CONF=$pc "$hold" >/dev/null
[[ $(sed -n 4,5p "$pc") == "# sp12: hold"*$'\n'"$want" ]] || fail "the hold goes right after [options]"
cp "$pc" "$scratch/once"
[[ -z $(SP12_PACMAN_CONF=$pc "$hold") ]] && cmp -s "$pc" "$scratch/once" ||
  fail "a second run changes nothing"
sed -i 's/^IgnorePkg = .*/IgnorePkg = limine/' "$pc"
printf 'IgnorePkg = limine\n' >>"$pc"
SP12_PACMAN_CONF=$pc "$hold" >/dev/null
[[ $(grep -c '^IgnorePkg' "$pc") == 1 && $(grep -c '^# sp12: hold' "$pc") == 1 && $(grep '^IgnorePkg' "$pc") == "$want" ]] ||
  fail "an outdated block and the first version's limine-only line are replaced, not duplicated"
grep -q 'omarchy/hooks/pre-refresh-pacman.d/sp12-hold-packages' "$root/pkg/sp12-flex-tools/PKGBUILD" ||
  fail "the package ships the hold hook"

# Closed-loop thermal limiter (sp12-thermal): exercises skin/battery/charger
# PID loops, PSU discharge guard, PROCHOT backoff, resume drift recovery,
# config overrides and --restore against a fake /sys tree.
python3 - "$u/usr/local/bin/sp12-thermal" "$scratch/thermal" <<'PY' || fail "sp12-thermal checks failed"
import importlib.machinery, importlib.util, os, sys

script, base = sys.argv[1], sys.argv[2]
loader = importlib.machinery.SourceFileLoader("sp12_thermal", script)
spec = importlib.util.spec_from_loader("sp12_thermal", loader)
mod = importlib.util.module_from_spec(spec)
sys.modules["sp12_thermal"] = mod
loader.exec_module(mod)

sys_root = os.path.join(base, "sys")
run_dir = os.path.join(base, "run")
conf_path = os.path.join(base, "thermal.conf")

def mk(rel, val):
    p = os.path.join(sys_root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(f"{val}\n")

EPP_FILE = "devices/system/cpu/cpu0/cpufreq/energy_performance_preference"
def epp():
    return open(os.path.join(sys_root, EPP_FILE)).read().strip()

def setup_sys():
    mk("class/hwmon/hwmon5/name", "surface_thermal")
    mk("class/hwmon/hwmon5/temp1_label", "I_RTS1")
    mk("class/hwmon/hwmon5/temp1_input", "36000")
    mk("class/hwmon/hwmon5/temp2_label", "I_RTS2")
    mk("class/hwmon/hwmon5/temp2_input", "40000")
    mk("class/hwmon/hwmon5/temp5_label", "I_RTS5")
    mk("class/hwmon/hwmon5/temp5_input", "36000")
    mk("class/hwmon/hwmon5/temp9_label", "I_VTS1")
    mk("class/hwmon/hwmon5/temp9_input", "36000")
    mk("class/hwmon/hwmon2/name", "surface_fan")
    mk("class/hwmon/hwmon2/fan1_input", "3000")
    mk("class/hwmon/hwmon6/name", "coretemp")
    mk("class/hwmon/hwmon6/temp1_input", "55000")
    mk("class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "30000000")
    mk("class/powercap/intel-rapl:0/constraint_1_power_limit_uw", "65000000")
    mk("class/powercap/intel-rapl:0/constraint_0_time_window_us", "27983872")
    mk("class/powercap/intel-rapl:0/max_energy_range_uj", "4294967296")
    mk("class/power_supply/ADP1/online", "1")
    mk("class/power_supply/BAT1/status", "Not charging")
    mk("class/power_supply/BAT1/power_now", "0")
    mk("class/power_supply/BAT1/capacity", "80")
    mk("class/platform-profile/platform-profile-0/profile", "balanced")
    mk(EPP_FILE, "balance_performance")
    mk("class/drm/card0/device/tile0/gt0/freq0/act_freq", "1500")
    mk("class/drm/card0/device/tile0/gt0/freq0/throttle/reasons", "none")
    mk("class/drm/card0/device/tile0/gt0/freq0/throttle/reason_prochot", "0")

setup_sys()
profiles, opts = mod.load_config(conf_path)
hw = mod.SysfsHardware(sys_root, use_dbus=False)
class FakeFan(mod.EcFan):
    def __init__(self):
        super().__init__("/nonexistent")
        self.sent = []
    def send(self, curve):
        self.sent.append(curve)
fan = FakeFan()
ctrl = mod.ThermalController(hw, profiles, opts, run_dir, fan=fan)
ctrl.snapshot_orig()

# 1. Cool balanced state caps boot 30W/65W down to 25W/55W and sets the fan curve.
st = ctrl.step(dt=2.0, force_write=True)
assert st["limiter"] == "nominal" and st["pl1_w"] == 25.0 and st["pl2_w"] == 55.0, st
assert fan.sent == [(38.0, 39.0, 43.0, 12)], fan.sent
assert epp() == "64", epp()
mk("class/power_supply/ADP1/online", "0")
ctrl.step(dt=2.0)
assert epp() == "128", epp()
mk("class/platform-profile/platform-profile-0/profile", "low-power")
ctrl.step(dt=2.0)
assert epp() == "192", epp()
mk("class/platform-profile/platform-profile-0/profile", "balanced")
mk("class/power_supply/ADP1/online", "1")
ctrl.step(dt=2.0)

# 2. Rising skin temperature above 45C engages skin PID without a jump, and
#    tapers PL2.
prev = st
for temp_mc in (44000, 44800, 45500, 46000, 46500, 46500, 46500, 46500, 46500):
    mk("class/hwmon/hwmon5/temp9_input", str(temp_mc))
    st = ctrl.step(dt=2.0)
    assert prev["pl1_w"] - st["pl1_w"] <= 1.75, (prev, st)
    if temp_mc == 44800:
        assert 40.0 < st["pl2_w"] < 55.0, st
    prev = st
assert st["limiter"] == "skin" and st["pl1_w"] < 22.0, st
assert st["pl2_w"] <= st["pl1_w"] + 6.5 and st["tau_s"] == 4.0, st

# 3. Switching to performance raises ceiling and relaxes toward 48C target.
mk("class/platform-profile/platform-profile-0/profile", "performance")
prev_pl1 = st["pl1_w"]
for _ in range(4):
    st = ctrl.step(dt=2.0)
assert st["skin_target_c"] == 48.0 and st["pl1_w"] > prev_pl1, st

# 4. Charger hotspot (I_RTS2) guardrail takes over when charger heats up.
mk("class/hwmon/hwmon5/temp9_input", "38000")
ctrl.skin_pid.reset()
for temp_mc in (58000, 59500, 60500, 61000, 61000):
    mk("class/hwmon/hwmon5/temp2_input", str(temp_mc))
    st = ctrl.step(dt=2.0)
assert st["limiter"] == "charger" and st["pl1_w"] < 30.0, st
assert st["fan_boost"] and fan.sent[-1] == (33.0, 34.0, 39.0, 21), fan.sent[-1]

#    A failed read of that sensor keeps the limit.
os.rename(os.path.join(sys_root, "class/hwmon/hwmon5/temp2_input"), os.path.join(base, "gone"))
before = st["pl1_w"]
st = ctrl.step(dt=2.0)
assert st["limiter"] == "charger" and st["pl1_w"] <= before, st

# 5. AC PSU discharge guard ignores a short discharge, trims PL1 on a lasting
#    one, and leaves bursts (PL2) alone.
mk("class/hwmon/hwmon5/temp2_input", "40000")
ctrl.chg_pid.reset()
mk("class/power_supply/BAT1/status", "Discharging")
mk("class/power_supply/BAT1/power_now", "6000000")
for _ in range(4):
    st = ctrl.step(dt=2.0)
assert st["limiter"] != "psu_bcdr", st
for _ in range(20):
    st = ctrl.step(dt=2.0)
assert st["limiter"] == "psu_bcdr" and 15.0 <= st["pl1_w"] < 28.0, st
assert st["pl2_w"] == 65.0 and not st["fan_boost"], st
#    It stops cutting as soon as the charger keeps up, then recovers slowly.
held = st["pl1_w"]
mk("class/power_supply/BAT1/status", "Charging")
for _ in range(5):
    st = ctrl.step(dt=2.0)
assert st["pl1_w"] == held, (held, st)
for _ in range(20):
    st = ctrl.step(dt=2.0)
assert held < st["pl1_w"] <= held + 5.0, (held, st)

# 6. Hardware PROCHOT catch backs off PL1 immediately.
mk("class/power_supply/BAT1/status", "Not charging")
mk("class/power_supply/BAT1/power_now", "0")
ctrl.psu_guard.reset()
st_before = ctrl.step(dt=2.0)
mk("class/drm/card0/device/tile0/gt0/freq0/throttle/reason_prochot", "1")
st_ph = ctrl.step(dt=2.0)
assert st_ph["limiter"] == "prochot" and st_ph["pl1_w"] <= st_before["pl1_w"] - 3.0, st_ph
mk("class/drm/card0/device/tile0/gt0/freq0/throttle/reason_prochot", "0")

# 7. Suspend/resume RAPL reset is automatically detected and re-applied.
mk("class/powercap/intel-rapl:0/constraint_0_power_limit_uw", "30000000")
st_res = ctrl.step(dt=2.0)
assert hw.read_rapl()[0] == st_res["pl1_w"], hw.read_rapl()

# 8. --restore brings back original boot 30W/65W/28s limits.
ctrl.restore()
pl1, pl2, tau = hw.read_rapl()
assert pl1 == 30.0 and pl2 == 65.0 and tau == 27983872, (pl1, pl2, tau)
assert fan.sent[-1] == mod.FAN_DEFAULT, fan.sent[-1]
assert epp() == "0", epp()

# 9. Config file overrides take effect.
with open(conf_path, "w") as f:
    f.write("psu_guard=0\nbalanced_skin_c=43.5\nperformance_max_pl1_w=20.0\nperformance_max_pl2_w=40\nfan_control=0\n")
p2, o2 = mod.load_config(conf_path)
assert o2["psu_guard"] is False and p2["balanced"].skin_target_c == 43.5 and p2["performance"].max_pl1_ac_w == 20.0
assert p2["performance"].max_pl2_ac_w == 40.0 and o2["fan_control"] is False

# 10. PPD D-Bus profile takes precedence over sysfs (maps power-saver -> low-power).
hw_dbus = mod.SysfsHardware(sys_root, use_dbus=True)
hw_dbus._query_ppd_profile = lambda: "performance"
os.remove(os.path.join(sys_root, "class/platform-profile/platform-profile-0/profile"))
assert hw_dbus.read_profile() == "performance"
hw_dbus._ppd_checked_at = 0.0
hw_dbus._query_ppd_profile = lambda: "low-power"
assert hw_dbus.read_profile() == "low-power"

# 11. Event-driven PPD mode uses cached profile without polling busctl, and
#     adaptive polling backs off to 10 s when cool/idle.
calls = [0]
def count_poll():
    calls[0] += 1
    return "balanced"
hw_dbus._query_ppd_profile = count_poll
hw_dbus.enable_ppd_event_mode(True)
hw_dbus.set_ppd_profile("power-saver")
hw_dbus._ppd_checked_at = 0.0
assert hw_dbus.read_profile() == "low-power" and calls[0] == 0
cool_state = {
    "limiter": "nominal",
    "pkg_w": 2.5,
    "ac_online": False,
    "bat_status": "Discharging",
    "skin_target_c": 45.0,
    "batt_target_c": 48.0,
    "charger_target_c": 56.0,
    "temps_c": {"I_VTS1": 34.0, "I_RTS5": 32.0, "I_RTS2": 36.0},
}
assert mod.next_poll_interval(cool_state) == mod.IDLE_POLL_INTERVAL_S
warm_state = dict(cool_state, temps_c={"I_VTS1": 41.0, "I_RTS5": 32.0, "I_RTS2": 36.0})
assert mod.next_poll_interval(warm_state) == mod.POLL_INTERVAL_S
loaded_state = dict(cool_state, pkg_w=12.0)
assert mod.next_poll_interval(loaded_state) == mod.POLL_INTERVAL_S
PY

for f in "usr/bin/sp12-thermal" "usr/lib/systemd/system/sp12-thermal.service" \
  "usr/lib/udev/rules.d/70-sp12-thermal.rules" "usr/lib/systemd/system-sleep/sp12-thermal"; do
  grep -q "$f" "$root/pkg/sp12-flex-tools/PKGBUILD" || fail "the package installs $f"
done

python3 "$root/pkg/sp12-flex-tools/test-nfc.py" "$u/usr/lib/sp12/sp12-nfc" || fail "sp12-nfc: touches and claims"

echo "ok - sp12-flex-tools Flex Keyboard, touchpad, power-tune and thermal checks"
