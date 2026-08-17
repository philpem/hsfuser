/*
 * dbgscr_format.c - our own CDbgScr::Format, replacing the vendor's.
 *
 * WHY. The shipped Format has a bug: `%f` consumes an 8-byte double, but a
 * minority of call sites push a 4-byte `float *` -- the argument form of the
 * *other* float specifier, `%C` (complex). Those `%f`s read two consecutive
 * pointers as one IEEE double, get NaN or +/-inf, and print INT_MIN. See
 * docs/debug-trace.md section 9 for the full derivation; this file only
 * implements what that section specifies.
 *
 * HOW IT DISPLACES THE VENDOR COPY. Six linked objects each carry a Format,
 * and build.sh used to localise them so they could coexist. It now WEAKENS them
 * instead and keeps them global, so this strong definition wins for every one of
 * the ~800 named relocations per module. No byte-patching anywhere. The six
 * copies were verified identical (169 instructions each) before doing this, so
 * collapsing them to one changes nothing in five modules.
 *
 * THE RULE THIS FILE EXISTS FOR. Bug-compatible with the vendor EVERYWHERE it
 * is observable, and deliberately not bug-compatible on the one path being
 * fixed. Every quirk below is deliberate; "tidying" any of them changes trace
 * output, which is the one thing this must not do.
 */
#include <stdarg.h>
#include <string.h>

/*
 * The vendor's own helpers. Using these rather than libc is not fussiness:
 * Float2Str is what renders the digits, so calling it keeps every unaffected
 * number byte-identical instead of merely close.
 */
extern int   OsStrLen(const char *s);
extern char *OsStrCat(char *dst, const char *src);
extern char *OsStrnCpy(char *dst, const char *src, int n);
extern int   OsSprintf(char *dst, const char *fmt, ...);
extern void  Float2Str__FPcf(char *dst, float v);
extern int   __ls__7CDbgScrPc(void *self, const char *s);

/*
 * Buffer geometry copied from the vendor: the output is bounded by a check of
 * `length <= 0x18f`, i.e. the loop stops once 399 characters have accumulated.
 * The vendor's buffers sit 0x320 apart, so a conversion may overshoot that
 * bound by its own length; ours are larger so the overshoot cannot corrupt
 * anything, while the 0x18f test is reproduced exactly so truncation happens in
 * the same place.
 */
#define OUT_LIMIT 0x18f
#define OUT_SZ    1024
#define TMP_SZ    1024

/* %s is bounded at 400 bytes by OsStrnCpy in the original. Carried across
 * exactly: a shim that is merely safer still counts as changed output. */
#define STR_LIMIT 0x190

int Format__7CDbgScrPce(void *self, const char *fmt, ...);

int Format__7CDbgScrPce(void *self, const char *fmt, ...)
{
    static char out[OUT_SZ];
    static char tmp[TMP_SZ];

    /*
     * ARGUMENTS ARE WALKED WITH va_arg, NOT INDEXED OFF &fmt.
     *
     * The vendor indexes slots directly (`lea 0xc(%ebp)`, index from 1) and the
     * obvious way to mirror that is to take `&fmt` and index past it. That does
     * not work: GCC 2.x kept parameters in their incoming stack slots, but a
     * modern compiler at -O2 may spill a named parameter somewhere else
     * entirely, so `(&fmt)[1]` reads whatever happened to land there rather
     * than the first vararg. It builds, links, and produces garbage -- here it
     * broke training outright rather than merely printing wrong numbers.
     *
     * va_arg gives the same slot arithmetic portably: on this ABI `unsigned`
     * advances one slot and `double` advances two, which is exactly the
     * distinction the whole bug turns on.
     */
    va_list ap;
    int pos = 0;            /* read position in fmt  (%esi) */
    int len = 0;            /* output length         (%ebx) */
    int flen;

    out[0] = '\0';
    tmp[0] = '\0';
    va_start(ap, fmt);

    /* The enabled test: *(int *)this != 1 means tracing is off, and Format
     * returns 0 without touching its arguments. */
    if (*(const int *)self != 1) {
        va_end(ap);
        return 0;
    }

    flen = OsStrLen(fmt);

    while (pos < flen) {
        char c = fmt[pos];

        if (c != '%') {
            /*
             * Literal handling, and all three cases are load-bearing:
             * tab becomes TWO SPACES, and newline and carriage return are
             * DROPPED ENTIRELY rather than emitted. Passing them through would
             * change every multi-line trace entry in the file.
             */
            if (c == '\t') {
                out[len++] = ' ';
                out[len++] = ' ';
                pos++;
            } else if (c == '\n' || c == '\r') {
                pos++;                  /* consumed, emits nothing */
            } else {
                out[len] = c;
                pos++;
                len++;
            }
        } else {
            unsigned char ch;
            int idx;

            pos++;                      /* step past '%' */
            ch  = (unsigned char)fmt[pos];
            idx = (signed char)(unsigned char)(ch - 0x43);

            /*
             * Range test is UNSIGNED in the original (`cmp $0x35; ja`), so
             * anything below 'C' wraps to a huge value and lands in the default
             * alongside anything above 'x'.
             */
            if ((unsigned)idx > 0x35u) {
                /*
                 * THE SWALLOW, and it is subtler than "emits nothing": the
                 * default path does not advance `pos`, so the loop comes back
                 * round and re-reads the specifier character as a LITERAL. The
                 * net effect is that the '%' disappears and the character after
                 * it is printed. Consumes no argument.
                 */
                out[len] = '\0';
                if (len > OUT_LIMIT) break;
                continue;
            }

            switch (ch) {
            case 'c':
                /* one slot, read as a SIGNED byte (movsbl) */
                OsSprintf(tmp, "%c", (int)(signed char)(va_arg(ap, unsigned) & 0xff));
                OsStrCat(out, tmp);
                len += OsStrLen(tmp);
                pos++;
                break;

            case 's':
                /* one slot, bounded copy -- note it does NOT go through
                 * OsSprintf in the original, it copies straight into tmp */
                OsStrnCpy(tmp, va_arg(ap, const char *), STR_LIMIT);
                OsStrCat(out, tmp);
                len += OsStrLen(tmp);
                pos++;
                break;

            case 'd':
                OsSprintf(tmp, "%d", va_arg(ap, int));
                OsStrCat(out, tmp);
                len += OsStrLen(tmp);
                pos++;
                break;

            case 'x':
                OsSprintf(tmp, "%x", va_arg(ap, unsigned));
                OsStrCat(out, tmp);
                len += OsStrLen(tmp);
                pos++;
                break;

            case 'e':
            case 'f':
            case 'g': {
                /*
                 * THE FIX, and the only place this file is deliberately not
                 * bug-compatible.
                 *
                 * A well-formed caller promoted a `float`, so the double it
                 * pushed is always representable as a float again. A caller
                 * that pushed a `float *` instead leaves two pointers here,
                 * whose bit pattern as a double is astronomically large or
                 * NaN -- so narrowing it back to float overflows. That test is
                 * EXACT on this memory map rather than heuristic: no pointer we
                 * can see lands inside float range (docs section 9.8).
                 */
                va_list peek;
                double d;
                float  f;

                /* Look at the eight bytes without consuming them, so the
                 * decision below can consume either two slots or one. */
                va_copy(peek, ap);
                d = va_arg(peek, double);
                va_end(peek);
                f = (float)d;

                if (f - f == 0.0f) {           /* finite: a real double */
                    (void)va_arg(ap, double);  /* two slots, as the vendor */
                    Float2Str__FPcf(tmp, f);
                } else {
                    /*
                     * The pointer form. Print what the caller meant -- ONE
                     * value, because the caller wrote %f and a complex pair
                     * would invent structure the format string does not claim.
                     *
                     * Advance ONE slot, which is what the caller actually
                     * pushed. This deliberately differs from %C, which advances
                     * two and is itself mis-specified (section 9.9.0). Copying
                     * that here would faithfully reproduce a latent bug and
                     * leave the rest of the line misread, which is the very
                     * thing being repaired.
                     */
                    const float *p = va_arg(ap, const float *);   /* ONE slot */
                    Float2Str__FPcf(tmp, p ? p[0] : 0.0f);
                }
                OsStrCat(out, tmp);
                len += OsStrLen(tmp);
                pos++;
                break;
            }

            case 'C': {
                /*
                 * Complex, rendered "re + j im" or "re - j im" -- the sign is
                 * folded into the separator and the imaginary part negated, so
                 * a negative imaginary part never prints as "+ j -2".
                 *
                 * Advances TWO slots while reading one, exactly as shipped.
                 * That is a latent bug (section 9.9.0) but it is invisible: every
                 * live %C format string has a single conversion at the end.
                 * Left alone because changing it would alter no output today.
                 */
                const float *p = va_arg(ap, const float *);
                float re = p ? p[0] : 0.0f;
                float im = p ? p[1] : 0.0f;
                (void)va_arg(ap, unsigned);   /* %C advances TWO -- see 9.9.0 */

                Float2Str__FPcf(tmp, re);
                if (im >= 0.0f) {
                    OsStrCat(tmp, " + j ");
                } else {
                    OsStrCat(tmp, " - j ");
                    im = -im;
                }
                Float2Str__FPcf(tmp + OsStrLen(tmp), im);
                OsStrCat(out, tmp);
                len += OsStrLen(tmp);
                pos++;
                break;
            }

            default:
                /* unreachable: the jump table covers C..x and everything
                 * outside went to the swallow above */
                break;
            }
        }

        out[len] = '\0';
        if (len > OUT_LIMIT)
            break;
    }

    va_end(ap);
    out[len] = '\0';
    __ls__7CDbgScrPc(self, out);
    return len;
}
