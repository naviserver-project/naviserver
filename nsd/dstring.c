/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * The Initial Developer of the Original Code and related documentation
 * is America Online, Inc. Portions created by AOL are Copyright (C) 1999
 * America Online, Inc. All Rights Reserved.
 *
 */


/*
 * dstring.c --
 *
 *      Tcl_DString routines.  Ns_DString's are now compatible
 *      with Tcl_DString's.
 */

#include "nsd.h"


/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringVarAppend --
 *
 *      Append a variable number of string arguments to a dstring.
 *
 * Results:
 *      Pointer to current dstring value.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

char *
Ns_DStringVarAppend(Tcl_DString *dsPtr, ...)
{
    register const char *s;
    va_list              ap;

    va_start(ap, dsPtr);
    for (s = va_arg(ap, char *); s != NULL; s = va_arg(ap, char *)) {
        Tcl_DStringAppend(dsPtr, s, TCL_INDEX_NONE);
    }
    va_end(ap);

    return dsPtr->string;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringExport --
 *
 *      Return a copy of the string value on the heap.
 *      Tcl_DString is left in an initialized state.
 *
 * Results:
 *      Pointer to ns_malloc'ed string which must be eventually freed.
 *
 * Side effects:
 *      None.
 *
 *
 *----------------------------------------------------------------------
 */

char *
Ns_DStringExport(Tcl_DString *dsPtr)
{
    char   *s;
    size_t  size;

    NS_NONNULL_ASSERT(dsPtr != NULL);

#ifdef SAME_MALLOC_IN_TCL_AND_NS
    /*
     * The following code saves a memory duplication in case the Tcl_DString
     * was allocated with the same memory allocator from Tcl as used for
     * freeing in NaviServer. This is the case, when both Tcl (+ SYSTEM_MALLOC
     * patch) and NaviServer were compiled with SYSTEM_MALLOC, or both without
     * it. The save assumption is that we cannot trust on this and we do not
     * define this flag.
     */
    if (dsPtr->string != dsPtr->staticSpace) {
        s = dsPtr->string;
        dsPtr->string = dsPtr->staticSpace;
    } else {
        size = (size_t)dsPtr->length + 1u;
        s = ns_malloc(size);
        memcpy(s, dsPtr->string, size);
    }
#else
    size = (size_t)dsPtr->length + 1u;
    s = ns_malloc(size);
    if (likely(s != NULL)) {
        memcpy(s, dsPtr->string, size);
    }
#endif
    Tcl_DStringFree(dsPtr);

    return s;
}


/*
 *----------------------------------------------------------------------
 * Ns_DStringAppendArg --
 *
 *      Append a string including its terminating null byte.
 *
 * Results:
 *      Pointer to the current string value.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

char *
Ns_DStringAppendArg(Tcl_DString *dsPtr, const char *bytes)
{
    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(bytes != NULL);

    return Tcl_DStringAppend(dsPtr, bytes, (TCL_SIZE_T)strlen(bytes) + 1);
}


/*
 *----------------------------------------------------------------------
 * Ns_DStringPrintf --
 *
 *      Append a sequence of values using a format string.
 *
 * Results:
 *      Pointer to the current string value.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

char *
Ns_DStringPrintf(Tcl_DString *dsPtr, const char *fmt, ...)
{
    char           *str;
    va_list         ap;

    NS_NONNULL_ASSERT(dsPtr != NULL);

    va_start(ap, fmt);
    str = Ns_DStringVPrintf(dsPtr, fmt, ap);
    va_end(ap);

    return str;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringVPrintf --
 *
 *      Append a sequence of values using a format string.
 *
 * Results:
 *      Pointer to the current string value.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

char *
Ns_DStringVPrintf(Tcl_DString *dsPtr, const char *fmt, va_list apSrc)
{
    char      *buf;
    int        result;
    TCL_SIZE_T origLength, newLength;
    size_t     bufLength;
    va_list    ap;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(fmt != NULL);

    origLength = dsPtr->length;

    /*
     * Extend the dstring, trying first to fit everything in the
     * static space (unless it is unreasonably small), or if
     * we already have an allocated buffer just bump it up by 1k.
     */

    if (dsPtr->spaceAvl < TCL_INTEGER_SPACE) {
        newLength = dsPtr->length + 1024;
    } else {
        newLength = dsPtr->spaceAvl -1; /* leave space for dstring NIL */
    }
    Tcl_DStringSetLength(dsPtr, newLength);

    /*
     * Now that any dstring buffer relocation has taken place it is
     * safe to point into the middle of it at the end of the
     * existing data.
     */

    buf = dsPtr->string + origLength;
    bufLength = (size_t)newLength - (size_t)origLength;

    va_copy(ap, apSrc);
    result = vsnprintf(buf, bufLength, fmt, ap);
    va_end(ap);

    /*
     * Check for overflow and retry. For win32 just double the buffer size
     * and iterate, otherwise we should get this correct first time.
     */
#if defined(_WIN32) && (!defined(_MSC_VER) || _MSC_VER < 1900)
    while (result == -1 && errno == ERANGE) {
        newLength = dsPtr->spaceAvl * 2;
#else
    if ((size_t)result >= bufLength) {
        newLength = dsPtr->spaceAvl + ((TCL_SIZE_T)result - (TCL_SIZE_T)bufLength);
#endif
        Tcl_DStringSetLength(dsPtr, newLength);

        buf = dsPtr->string + origLength;
        bufLength = (size_t)newLength - (size_t)origLength;

        va_copy(ap, apSrc);
        result = vsnprintf(buf, bufLength, fmt, ap);
        va_end(ap);
    }

    /*
     * Set the dstring buffer to the actual length.
     * NB: Eat any errors.
     */

    if (result > 0) {
        Tcl_DStringSetLength(dsPtr, origLength + (TCL_SIZE_T)result);
    } else {
        Tcl_DStringSetLength(dsPtr, origLength);
    }

    return dsPtr->string;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringAppendArgv --
 *
 *      Convert the contents of a Tcl_DString (containing a sequence of
 *      NUL-terminated strings packed consecutively) into a conventional
 *      argv-style vector of 'char *'.
 *
 *     The function scans the existing dstring contents (which must consist of
 *      NUL-terminated strings, followed by a terminating NUL) and appends an
 *      array of (argc+1) char* pointers referencing these strings. The array
 *      is NULL-terminated for standard argv semantics.
 *
 *      Memory for the pointer vector is allocated within the same dstring
 *      buffer, immediately after the current string data, with alignment
 *      padding to satisfy platform requirements.
 *
 * Results:
 *      Returns a `char **` pointing to a NULL-terminated argv array,
 *      suitable for use with APIs expecting argc/argv pairs.
 *
 * Side effects:
 *      - The DString is resized to provide space for the argv array.
 *      - The argv pointers remain valid as long as the DString is not
 *        modified or freed.
 *      - The caller must not free the argv elements individually.
 *
 * Example:
 *      Suppose dsPtr contains "foo\0bar\0baz\0". After calling this
 *      function, the returned argv will be:
 *
 *          argv[0] = "foo"
 *          argv[1] = "bar"
 *          argv[2] = "baz"
 *          argv[3] = NULL
 *
 *----------------------------------------------------------------------
 */

char **
Ns_DStringAppendArgv(Tcl_DString *dsPtr)
{
    char       *s, *base;
    char      **argv;
    const void *argv_start;
    TCL_SIZE_T  i, argc, oldLen, pad, vecsz;

    NS_NONNULL_ASSERT(dsPtr != NULL);

    /* Count NUL-terminated strings in dsPtr->string until the first '\0' */
    argc = 0;
    s = dsPtr->string;
    while (*s != '\0') {
        ++argc;
        s += strlen(s) + 1u;
    }

    /* Save current used length before resizing (might realloc) */
    oldLen = dsPtr->length;

    /* Reserve padding + space for (argc+1) pointers (NULL-terminated) */
    pad   = (TCL_SIZE_T)(NS_ALIGNOF(char*) - 1);
    vecsz = (TCL_SIZE_T)sizeof(char*) * (argc + 1);
    Tcl_DStringSetLength(dsPtr, oldLen + pad + vecsz);

    /* Find an aligned address within the (possibly moved) buffer */
    base = dsPtr->string + oldLen;
    argv_start = ns_align_up(base, NS_ALIGNOF(char*));

    /* Avoid pointer-to-pointer cast that can trigger -Wcast-align */
    memcpy(&argv, &argv_start, sizeof(argv));

    /* Fill argv with pointers to the strings */
    s = dsPtr->string;
    for (i = 0; i < argc; ++i) {
        argv[i] = s;
        s += strlen(s) + 1u;
    }
    argv[i] = NULL;

    return argv;
}

#ifdef NS_WITH_DEPRECATED
/*
 *----------------------------------------------------------------------
 * Ns_DStringPop --
 *
 *      Allocate a new dstring.
 *      Deprecated.
 *
 * Results:
 *      Pointer to Ns_DString.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

Tcl_DString *
Ns_DStringPop(void)
{
    Tcl_DString *dsPtr;

    dsPtr = ns_malloc(sizeof(Ns_DString));
    Tcl_DStringInit(dsPtr);
    return dsPtr;
}

/*
 *----------------------------------------------------------------------
 * Ns_DStringPush --
 *
 *      Free a dstring.
 *      Deprecated.
 *
 * Results:
 *  None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

void
Ns_DStringPush(Tcl_DString *dsPtr)
{
    Tcl_DStringFree(dsPtr);
    ns_free(dsPtr);
}
#endif

/*----------------------------------------------------------------------
 *
 * Ns_DStringAppendPrintable --
 *
 *      Append buffer containing potentially non-printable characters in
 *      printable way to an already initialized DString. The function appends
 *      printable characters and space as is, and appends otherwise the hex
 *      code if the bytes with a \x prefix.
 *
 * Results:
 *      DString value.
 *
 * Side effects:
 *      Appends to the DString
 *
 *----------------------------------------------------------------------
 */
char *
Ns_DStringAppendPrintable(Tcl_DString *dsPtr, bool indentMode, bool tabExpandMode, const char *buffer, size_t len)
{
    size_t i;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(buffer != NULL);

    for (i = 0; i < len; i++) {
        unsigned char c = UCHAR(buffer[i]);

        if (c == '\n' && indentMode) {
            Tcl_DStringAppend(dsPtr, "\n:    ", 6);
        } else if (c == '\t' && tabExpandMode) {
            Tcl_DStringAppend(dsPtr, "    ", 4);
        } else if ((CHARTYPE(print, c) == 0) || (c > UCHAR(127))) {
            Ns_DStringPrintf(dsPtr, "\\x%.2x", (c & 0xffu));
        } else {
            Ns_DStringPrintf(dsPtr, "%c", c);
        }
    }

    return dsPtr->string;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringAppendEscaped --
 *
 *      Scans the input string for special characters (newline, carriage return,
 *      tab, backslash, and double-quote) and appends an escaped version of the
 *      string to the given Tcl_DString. Each occurrence of a special character is
 *      replaced by its corresponding escape sequence:
 *
 *          "\n"   for newline
 *          "\r"   for carriage return
 *          "\t"   for tab
 *          "\\"   for backslash
 *          "\""   for double-quote
 *
 *      Other ASCII control characters and DEL are escaped as \xHH. Bytes
 *      above 0x7f are preserved, including UTF-8 sequences. The input is a
 *      NUL-terminated C string; NUL terminates the input and is not appended.
 *      If no special character is found in the remainder of the input string,
 *      the rest of the string is appended as is.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      The content of the Tcl_DString pointed to by dsPtr is modified by appending
 *      the escaped version of inputString.
 *
 *----------------------------------------------------------------------
 */
char *
Ns_DStringAppendEscaped(Tcl_DString *dsPtr, const char *inputString)
{
    const char *nextSpecialChar;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(inputString != NULL);

    do {
        nextSpecialChar = inputString;
        while (*nextSpecialChar != '\0') {
            unsigned char c = UCHAR(*nextSpecialChar);

            if (c < 0x20u || c == 0x7fu || c == '\\' || c == '"') {
                break;
            }
            ++nextSpecialChar;
        }
        if (*nextSpecialChar == '\0') {
            nextSpecialChar = NULL;
        }
        if (nextSpecialChar == NULL) {
            /*
             * No break-char found, append all and stop
             */
            Tcl_DStringAppend(dsPtr, inputString, TCL_INDEX_NONE);
        } else {
            /*
             * Append the break-char free prefix
             */
            Tcl_DStringAppend(dsPtr, inputString, (TCL_SIZE_T)(nextSpecialChar - inputString));

            /*
             * Escape the break-char
             */
            switch (*nextSpecialChar) {
            case '\n':
                Tcl_DStringAppend(dsPtr, "\\n", 2);
                break;
            case '\r':
                Tcl_DStringAppend(dsPtr, "\\r", 2);
                break;
            case '\t':
                Tcl_DStringAppend(dsPtr, "\\t", 2);
                break;
            case '"':
                Tcl_DStringAppend(dsPtr, "\\\"", 2);
                break;
            case '\\':
                Tcl_DStringAppend(dsPtr, "\\\\", 2);
                break;
            default:
                Ns_DStringPrintf(dsPtr, "\\x%02x", (unsigned int)UCHAR(*nextSpecialChar));
                break;
            }

            /*
             * Check for further protected characters after the break char.
             */
            inputString = nextSpecialChar + 1;
        }
    } while (nextSpecialChar != NULL);

    return dsPtr->string;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringAppendAtom --
 *
 *      Append an atom name using its stored length. The caller supplies
 *      any list separators or quoting.
 *
 * Results:
 *      Pointer to the current dstring value.
 *
 * Side effects:
 *      Appends the atom name to dsPtr.
 *
 *----------------------------------------------------------------------
 */
char *
Ns_DStringAppendAtom(Tcl_DString *dsPtr, NsAtomId id)
{
    TCL_SIZE_T length;
    const char *name = NsAtomName(id, &length);

    return Tcl_DStringAppend(dsPtr, name, length);
}


/*----------------------------------------------------------------------
 *
 * Ns_DStringAppendTime --
 *
 *      Append the given time to DString formatted in a uniform way.
 *
 * Results:
 *      DString value
 *
 * Side effects:
 *      Appends to the DString
 *
 *----------------------------------------------------------------------
 */
char *
Ns_DStringAppendTime(Tcl_DString *dsPtr, const Ns_Time *timePtr)
{
    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(timePtr != NULL);

    if (timePtr->sec < 0 || (timePtr->sec == 0 && timePtr->usec < 0)) {
        Tcl_DStringAppend(dsPtr, "-", 1);
    }
    if (timePtr->usec == 0) {
        Ns_DStringPrintf(dsPtr, "%lld", llabs(timePtr->sec));
    } else {
        Ns_DStringPrintf(dsPtr, "%lld.%06ld",
                         llabs(timePtr->sec), labs(timePtr->usec));
        /*
         * Strip trailing zeros after comma dot.
         */
        while (dsPtr->string[dsPtr->length-1] == '0') {
            dsPtr->length --;
        }
    }
    return dsPtr->string;
}

/*----------------------------------------------------------------------
 *
 * Ns_DStringAppendSockState --
 *
 *      Append the provided Ns_SockState in human readable form
 *
 * Results:
 *      DString value
 *
 * Side effects:
 *      Appends to the DString
 *
 *----------------------------------------------------------------------
 */
const char *
Ns_DStringAppendSockState(Tcl_DString *dsPtr, Ns_SockState state)
{
    int    count = 0;
    size_t i;
    static const struct {
        Ns_SockState state;
        const char  *label;
    } options[] = {
        { NS_SOCK_NONE,      "NONE"},
        { NS_SOCK_READ,      "READ"},
        { NS_SOCK_WRITE,     "WRITE"},
        { NS_SOCK_EXCEPTION, "EXCEPTION"},
        { NS_SOCK_EXIT,      "EXIT"},
        { NS_SOCK_DONE,      "DONE"},
        { NS_SOCK_CANCEL,    "CANCEL"},
        { NS_SOCK_TIMEOUT,   "TIMEOUT"},
        { NS_SOCK_AGAIN,     "AGAIN"},
        { NS_SOCK_INIT,      "INIT"}
    };

    NS_NONNULL_ASSERT(dsPtr != NULL);

    for (i = 0; i<sizeof(options)/sizeof(options[0]); i++) {
        if ((options[i].state & state) != 0u) {
            if (count > 0) {
                Tcl_DStringAppend(dsPtr, "|", 1);
            }
            Tcl_DStringAppend(dsPtr, options[i].label, TCL_INDEX_NONE);
            count ++;
        }
    }
    return dsPtr->string;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringAppendTLSErrorStack --
 *
 *      Append the supplied OpenSSL error and all remaining errors from
 *      the calling thread's OpenSSL error queue to a Tcl_DString.
 *      Prefix the first error with ": " and separate subsequent errors
 *      with "; ". Each entry includes the numeric code and error text.
 *
 *      The caller supplies the first error, typically already removed
 *      from the queue by ERR_get_error(). If sslERRcode is zero, nothing
 *      is appended and the error queue is left untouched.
 *
 * Results:
 *      A pointer to the resulting DString contents, valid until the
 *      DString is modified or freed.
 *
 * Side effects:
 *      May grow the DString. When sslERRcode is nonzero, drains the
 *      calling thread's remaining OpenSSL error queue. Does not log.
 *
 *----------------------------------------------------------------------
 */
#if defined(HAVE_OPENSSL_EVP_H)
# include <openssl/err.h>
const char *
Ns_DStringAppendTLSErrorStack(Tcl_DString *dsPtr, unsigned long sslERRcode)
{
    if (sslERRcode != 0u) {
        char        errorBuffer[256];
        const char *separator = ": ";

        do {
            ERR_error_string_n(sslERRcode, errorBuffer, sizeof(errorBuffer));
            Ns_DStringPrintf(dsPtr, "%sOpenSSL errorCode:%lu errorString: %s",
                             separator, sslERRcode, errorBuffer);
            separator = "; ";
            sslERRcode = ERR_get_error();
        } while (sslERRcode != 0u);
    }

    return dsPtr->string;
}
#else
const char *
Ns_DStringAppendTLSErrorStack(Tcl_DString *dsPtr, unsigned long UNUSED(sslERRcode))
{
    return dsPtr->string;
}
#endif /* #if defined(HAVE_OPENSSL_EVP_H */

/*
 *----------------------------------------------------------------------
 *
 * Ns_DStringToObj --
 *
 *      This function moves a dynamic string's contents to a new Tcl_Obj. Be
 *      aware that this function does *not* check that the encoding of the
 *      contents of the dynamic string is correct; this is the caller's
 *      responsibility to enforce.
 *
 *      The function is essentially a copy of the internal function
 *      TclDStringToOb and is a counter part to Tcl_DStringResult.
 *
 * Results:
 *      The newly-allocated untyped (i.e., typePtr==NULL) Tcl_Obj with a
 *      reference count of zero.
 *
 * Side effects:
 *      The string is "moved" to the object. dsPtr is reinitialized to an
 *      empty string; it does not need to be Tcl_DStringFree'd after this if
 *      not used further.
 *
 *----------------------------------------------------------------------
 */
Tcl_Obj *
Ns_DStringToObj(Tcl_DString *dsPtr)
{
    Tcl_Obj *result;

    if (dsPtr->string == dsPtr->staticSpace) {
        if (dsPtr->length == 0) {
            result = Tcl_NewObj();
        } else {
            /*
             * Static buffer, so must copy.
             */
            result = Tcl_NewStringObj(dsPtr->string, dsPtr->length);
        }
    } else {
        /*
         * Dynamic buffer, so transfer ownership and reset.
         */
        result = Tcl_NewObj();
        result->bytes = dsPtr->string;
        result->length = dsPtr->length;
    }

    /*
     * Re-establish the DString as empty with no buffer allocated.
     */
    dsPtr->string = dsPtr->staticSpace;
    dsPtr->spaceAvl = TCL_DSTRING_STATIC_SIZE;
    dsPtr->length = 0;
    dsPtr->staticSpace[0] = '\0';

    return result;
}



/*
 *----------------------------------------------------------------------
 * Compatibility routines --
 *
 *  Wrappers for old Tcl_DString functions.
 *
 * Results:
 *      See Tcl_DString routine.
 *
 * Side effects:
 *      See Tcl_DString routine.
 *
 *----------------------------------------------------------------------
 */

void
Ns_DStringInit(Tcl_DString *dsPtr)
{
    Tcl_DStringInit(dsPtr);
}

void
Ns_DStringFree(Tcl_DString *dsPtr)
{
    Tcl_DStringFree(dsPtr);
}

void
Ns_DStringSetLength(Tcl_DString *dsPtr, TCL_SIZE_T length)
{
    Tcl_DStringSetLength(dsPtr, length);
}

void
Ns_DStringTrunc(Tcl_DString *dsPtr, TCL_SIZE_T length)
{
    Tcl_DStringSetLength(dsPtr, length);
}

char *
Ns_DStringNAppend(Tcl_DString *dsPtr, const char *bytes, TCL_SIZE_T length)
{
    return Tcl_DStringAppend(dsPtr, bytes, length);
}

char *
Ns_DStringAppend(Tcl_DString *dsPtr, const char *bytes)
{
    return Tcl_DStringAppend(dsPtr, bytes, TCL_INDEX_NONE);
}

char *
Ns_DStringAppendElement(Tcl_DString *dsPtr, const char *bytes)
{
    return Tcl_DStringAppendElement(dsPtr, bytes);
}

TCL_SIZE_T
Ns_DStringLength(const Tcl_DString *dsPtr)
{
    return dsPtr->length;
}

char *
Ns_DStringValue(const Tcl_DString *dsPtr)
{
    return dsPtr->string;
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
