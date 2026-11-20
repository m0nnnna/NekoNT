/*
 * NekoNT: single translation unit for the vendored LiberNT/ReactOS registry
 * hive engine. GPL-2.0-or-later / GPL-3.0-or-later code, see README.NekoNT.
 * Built with -fshort-wchar (2-byte WCHAR), separately from ntlayer.c.
 * The only NekoNT code here is the include order and three renames of
 * mkhive/rtl.c host stubs that NekoNT replaces in regcm.c.
 */
#include "cmlib/cmcheck.c"
#include "cmlib/cmheal.c"
#include "cmlib/cmindex.c"
#include "cmlib/cminit.c"
#include "cmlib/cmkeydel.c"
#include "cmlib/cmname.c"
#include "cmlib/cmse.c"
#include "cmlib/cmvalue.c"
#include "cmlib/hivebin.c"
#include "cmlib/hivecell.c"
#include "cmlib/hiveinit.c"
#include "cmlib/hivelog.c"
#include "cmlib/hivesum.c"
#include "cmlib/hivewrt.c"
#include "mkhive/mkhive.h"
#include "mkhive/cmi.c"

/* mkhive's RtlCompareUnicodeString reads one WCHAR past both strings and
   ignores length differences; its KeQuerySystemTime returns 0; its DbgPrint
   writes to stdout (the guest's console). regcm.c supplies fixed versions. */
#define RtlCompareUnicodeString mkhive_RtlCompareUnicodeString
#define KeQuerySystemTime mkhive_KeQuerySystemTime
#define DbgPrint mkhive_DbgPrint
#include "mkhive/rtl.c"
#undef RtlCompareUnicodeString
#undef KeQuerySystemTime
#undef DbgPrint

#include "config/cmbigdata.c"
#include "mkhive/registry.c"
#include "config/cmquery.c"
#include "regcm.c"
