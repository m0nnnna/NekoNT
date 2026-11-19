#!/bin/sh
# Boots the Windows 11 VM. Default: boot the install ISO unattended (Autounattend.xml + w11_api.exe on the virtual floppy share/).
# NOISO=1: boot the installed disk only. Guest COM1 -> serial.txt; HMP monitor on mon.sock (mon.py / type.py); VNC 127.0.0.1:7.
cd "$(dirname "$0")"
ISO=${ISO:-$HOME/Downloads/en-us_windows_11_iot_enterprise_ltsc_2024_x64_dvd_f6b14814.iso}
CD=""; [ -z "$NOISO" ] && CD="-drive file=$ISO,if=none,id=cd,media=cdrom,readonly=on -device ide-cd,drive=cd,bus=ahci.1,bootindex=1"
rm -f serial.txt mon.sock
exec qemu-system-x86_64 -enable-kvm -machine q35 -cpu host -smp 4 -m 8192 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=ovmf_vars.fd \
  -device ahci,id=ahci -drive file=w11.qcow2,if=none,id=hd,format=qcow2 -device ide-hd,drive=hd,bus=ahci.0,bootindex=2 $CD \
  -drive file=fat:floppy:rw:share,if=floppy,format=raw \
  -nic user,model=e1000e -vga std ${DISPLAYOPT:--display none -vnc 127.0.0.1:7} \
  -serial file:serial.txt -monitor unix:mon.sock,server,nowait -rtc base=localtime
