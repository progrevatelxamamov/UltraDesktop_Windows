/*------------------------------------------------------------------------*/
/* FatFs Unicode helpers (ffunicode.c replacement)                        */
/*                                                                        */
/* ff.c expects ff_oem2uni/ff_uni2oem/ff_wtoupper from the upstream       */
/* ffunicode.c, which we do not ship. Provide ASCII-only versions:        */
/* FF_LFN_UNICODE is 0 (TCHAR = char), all file names we handle are       */
/* ASCII, so identity conversion for < 0x80 (pass-through for the         */
/* remaining OEM bytes) is exact for our use.                             */
/*------------------------------------------------------------------------*/

#include <ff.h>

/* OEM (code page) to Unicode */
WCHAR ff_oem2uni(WCHAR oem, WORD cp)
{
    (void)cp;
    return oem;
}

/* Unicode to OEM (code page) */
WCHAR ff_uni2oem(DWORD uni, WORD cp)
{
    (void)cp;
    return (WCHAR)(uni < 0x100 ? uni : '?');
}

/* Uppercase a Unicode character (ASCII range only) */
DWORD ff_wtoupper(DWORD uni)
{
    if (uni >= 'a' && uni <= 'z')
        uni -= 0x20;
    return uni;
}
