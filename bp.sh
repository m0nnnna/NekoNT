#!/bin/sh
# usage: ./bp.sh exe  -> runs with the standard fill-path breakpoints, log in bp.log
export NT_BP="win32k.sys:dcb20:NtGdiPatBlt,win32k.sys:d7d0:SetSolidRGB,win32k.sys:b9a0:IntEngBitBlt,win32k.sys:19c50:IntEngPaint,win32k.sys:1172d0:GDIOBJ_ShareLockObj,win32k.sys:1159d0:GDIOBJ_vFreeObject,win32k.sys:116b10:GDIOBJ_vDeleteObject,win32k.sys:ed0c0:NtGdiDeleteObjectApp,win32k.sys:116400:GDIOBJ_hInsertObject,win32k.sys:116730:GDIOBJ_vSetObjectOwner,win32k.sys:116be0:GreDeleteObject,win32k.sys:eb3e0:DC_bAllocDcAttr,win32k.sys:ebf10:DC_vSetOwner,win32k.sys:ebff0:GreSetDCOwner,win32k.sys:1178b0:GdiPoolAllocate,win32k.sys:bbda0:UserGetDCEx,framebuf.dll:3350:DrvBitBlt,win32k.sys:ed440:DC_vUpdateFillBrush,win32k.sys:da50:EBRUSHOBJ_vUpdateFromDC,win32k.sys:167b00:IntGdiCreateSolidBrush,win32k.sys:167c30:NtGdiCreateSolidBrush,framebuf.dll:3670:DrvPaint,framebuf.dll:34a0:DrvCopyBits"
cd "$(dirname "$0")"
[ "${QUIET-1}" = 1 ] && export NT_QUIET=1
NT_WATCHDOG=8 NT_WIN32K=1 NT_W32K_SESSION=1 NT_FBDUMP=$PWD/bp.raw timeout 30 ./ntlayer $PWD/sysroot "C:\\windows\\system32\\$1" >bp.log 2>&1
