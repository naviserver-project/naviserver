/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 *
 * Copyright (C) 2026 Gustaf Neumann
 */

/*
 *----------------------------------------------------------------------
 *
 * nsatoms.c --
 *
 *      Implementation of the NaviServer global atom subsystem.
 *
 *      This module provides a small, shared registry of canonical
 *      string atoms backed by Tcl_Obj instances. A fixed set of
 *      core atoms with stable ids is initialized at startup, and
 *      additional atoms may be registered during module
 *      initialization before the registry is sealed.
 *
 *      The atom table is implemented as a dynamically resizable
 *      array indexed by NsAtomId. Each entry stores the canonical
 *      string, its length, and a shared Tcl_Obj representation.
 *
 *----------------------------------------------------------------------
 */

#include "ns.h"
#include "nsatoms.h"

typedef struct GlobalAtom {
    const char *name;      /* points to literal for core atoms, heap for dyn */
    TCL_SIZE_T  len;
    bool        ownedName;
} GlobalAtom;

typedef struct AtomTlsCache {
    Tcl_Obj  **objs;
    NsAtomId   cap;
} AtomTlsCache;

static GlobalAtom *atoms    = NULL;
static NsAtomId    nAtoms   = 0;    /* current count */
static NsAtomId    capAtoms = 0;    /* allocated capacity */

static Ns_Mutex atomLock = NULL;
static bool     atomInited = NS_FALSE;
static bool     atomSealed = NS_FALSE;

static Ns_Tls atomTls = NULL;

static void EnsureTlsCapacity(AtomTlsCache *c, NsAtomId need) NS_GNUC_NONNULL(1);
static void EnsureCapacity(NsAtomId need);
static void AtomTlsCleanup(ClientData clientData) NS_GNUC_NONNULL(1);
static AtomTlsCache *GetTlsCache(void) NS_GNUC_WARN_UNUSED_RESULT;
static void InitCoreAtomSpecs(void);
static NsAtomId FindAtomByName(const char *name, TCL_SIZE_T len)  NS_GNUC_NONNULL(1);

/*
 *----------------------------------------------------------------------
 *
 * EnsureCapacity --
 *
 *      Ensure that the global atom metadata table has room for at least
 *      the requested number of atom entries. When the currently allocated
 *      capacity is too small, this function grows the backing storage
 *      (typically by doubling the capacity) and zero-initializes the
 *      newly added slots so callers can safely fill in new entries.
 *
 *      This function manages process-wide storage for the atom registry
 *      (name/length/ownership flags). It is typically called during
 *      startup from NsAtomCoreInit() and NsAtomRegister() and is protected
 *      by the atomLock.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May reallocate the global atom table and update internal capacity
 *      tracking. Pointers into the old table become invalid after a growth.
 *      Newly allocated table elements are cleared to zero.
 *
 *----------------------------------------------------------------------
 */
static void
EnsureCapacity(NsAtomId need)
{
    if (need > capAtoms) {
        NsAtomId newCap = (capAtoms == 0) ? 16 : capAtoms;
        while (newCap < need) {
            newCap *= 2;
        }

        atoms = (GlobalAtom *)ns_realloc(atoms, (size_t)newCap * sizeof(GlobalAtom));
        memset(atoms + capAtoms, 0, (size_t)(newCap - capAtoms) * sizeof(GlobalAtom));
        capAtoms = newCap;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * EnsureTlsCapacity --
 *
 *      Ensure that the calling thread's atom object cache has room for at
 *      least the requested number of atom ids. When the per-thread cache
 *      is too small, this function grows the thread-local pointer vector
 *      and zero-initializes the new slots so NsAtomObj() can lazily create
 *      and cache Tcl_Obj instances on demand.
 *
 *      This function manages thread-local storage only. It does not
 *      resize the global atom registry; instead it mirrors the current
 *      global size so that each thread can cache its own Tcl_Obj objects
 *      without sharing refcounts across threads. It is typically called
 *      from NsAtomObj() and does not require atomLock protection because
 *      it operates on TLS owned exclusively by the current thread.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      May reallocate the calling thread's TLS cache vector and update
 *      its capacity tracking. Pointers into the old TLS vector become
 *      invalid after a growth. Newly allocated slots are cleared to zero.
 *
 *----------------------------------------------------------------------
 */
static void
EnsureTlsCapacity(AtomTlsCache *c, NsAtomId need)
{
    if (need > c->cap) {
        NsAtomId oldCap = c->cap;
        NsAtomId newCap = oldCap + 16;

        if (newCap < need) {
            newCap = need;
        }

        c->objs = (Tcl_Obj **)ns_realloc(c->objs, (size_t)newCap * sizeof(Tcl_Obj *));
        memset(c->objs + oldCap, 0, (size_t)(newCap - oldCap) * sizeof(Tcl_Obj *));

        c->cap = newCap;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * AtomTlsCleanup --
 *
 *      Thread-exit cleanup handler for the per-thread atom object cache.
 *      This function releases all Tcl_Obj instances cached for the current
 *      thread by decrementing their reference counts, then frees the cache
 *      vector and the cache structure itself.
 *
 *      The handler is registered via Tcl_CreateThreadExitHandler() when
 *      the cache is first created. It runs when the thread is finalized
 *      (i.e., during Tcl's per-thread shutdown), preventing leaks for
 *      threads that terminate before process exit.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Decrements reference counts of cached Tcl_Obj instances and frees
 *      thread-local heap memory associated with the atom cache.
 *
 *----------------------------------------------------------------------
 */
static void
AtomTlsCleanup(ClientData clientData)
{
    AtomTlsCache *c = (AtomTlsCache *)clientData;

    /*fprintf(stderr, "====== AtomTlsCleanup %p ============================\n", clientData);*/
    if (c != NULL) {
        for (NsAtomId i = 0; i < c->cap; i++) {
            if (c->objs[i] != NULL) {
                /*fprintf(stderr, "====== AtomTlsCleanup %p atom <%s>\n", clientData, Tcl_GetString(c->objs[i]));*/
                Tcl_DecrRefCount(c->objs[i]);
                c->objs[i] = NULL;
            }
        }
        ns_free(c->objs);
        c->objs = NULL;
        c->cap = 0;
        ns_free(c);
    }
}

/*
 *----------------------------------------------------------------------
 *
 * AtomsTlsInit --
 *
 *      Initialize the NaviServer thread-local storage slot used for
 *      per-thread atom caches. This function allocates a TLS slot via
 *      Ns_TlsAlloc() and associates AtomTlsCleanup() as the cleanup
 *      procedure for values stored in this slot.
 *
 *      The function is intended to be invoked exactly once through
 *      NS_INIT_ONCE() (typically from EnsureAtomTlsSlot()). It must
 *      not perform any additional side effects beyond allocating and
 *      initializing the TLS slot descriptor.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Allocates a NaviServer TLS slot and registers AtomTlsCleanup()
 *      as its cleanup procedure. For each thread that stores a value
 *      in this slot via Ns_TlsSet(), AtomTlsCleanup() will be invoked
 *      from NsCleanupTls() during controlled thread teardown.
 *
 *----------------------------------------------------------------------
 */
static void
AtomsTlsInit(void)
{
    /*
     * Called once via GetTlsCache().
     * Keep this function free of side effects beyond slot allocation.
     */
    Ns_TlsAlloc(&atomTls, AtomTlsCleanup);
}


/*
 *----------------------------------------------------------------------
 *
 * GetTlsCache --
 *
 *      Return the calling thread's atom TLS cache, creating it on first use.
 *      On first creation, this function allocates and zero-initializes the
 *      cache structure, stores it in a thread-local variable, and registers
 *      AtomTlsCleanup() as a thread-exit handler so cached Tcl_Obj instances
 *      are released when the thread terminates.
 *
 *      The cache is used by NsAtomObj() to lazily create and memoize
 *      per-thread Tcl_Obj representations of global atoms, avoiding shared
 *      refcount updates across threads.
 *
 * Results:
 *      A pointer to the calling thread's AtomTlsCache structure.
 *
 * Side effects:
 *      On first use in a thread, allocates heap memory for the cache and
 *      registers a thread-exit cleanup handler.
 *
 *----------------------------------------------------------------------
 */
static AtomTlsCache *
GetTlsCache(void)
{
    AtomTlsCache *c;

    /*
     * NS_INIT_ONCE() uses a function-local static control variable.
     * Therefore, call it from exactly ONE function.
     */
    NS_INIT_ONCE(AtomsTlsInit);

    c = (AtomTlsCache *)Ns_TlsGet(&atomTls);
    if (c == NULL) {
        c = (AtomTlsCache *)ns_calloc(1u, sizeof(*c));
        Ns_TlsSet(&atomTls, c);
    }
    return c;
}

/*
 *----------------------------------------------------------------------
 *
 * InitCoreAtomSpecs --
 *
 *      Initialize the specification data for the core (built-in) atoms.
 *      For each core atom id, this function sets the atom's canonical
 *      string and its precomputed string length. The strings assigned
 *      here are core-owned literals (i.e., not heap allocated), so the
 *      corresponding entries are marked as not owning their name storage.
 *
 *      This function only populates the metadata (name/len/ownedName).
 *      Creation of the Tcl_Obj representations (and refcount management)
 *      is performed by the caller (typically NsAtomInit()).
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Fills the global atom table entries for ids in the core range and
 *      sets ownedName to NS_FALSE for these atoms.
 *
 *----------------------------------------------------------------------
 */
static void
InitCoreAtomSpecs(void)
{
    atoms[NS_ATOM_EMPTY].name            = "";               atoms[NS_ATOM_EMPTY].len   = 0;
    atoms[NS_ATOM_true].name             = "true";           atoms[NS_ATOM_true].len    = 4;
    atoms[NS_ATOM_false].name            = "false";          atoms[NS_ATOM_false].len   = 5;
    atoms[NS_ATOM_0].name                = "0";              atoms[NS_ATOM_0].len       = 1;
    atoms[NS_ATOM_1].name                = "1";              atoms[NS_ATOM_1].len       = 1;

    atoms[NS_ATOM_3].name                = "3";              atoms[NS_ATOM_3].len = 1;
    atoms[NS_ATOM_DASH_offset].name      = "-offset";        atoms[NS_ATOM_DASH_offset].len = 7;
    atoms[NS_ATOM_DASH_output].name      = "-output";        atoms[NS_ATOM_DASH_output].len = 7;
    atoms[NS_ATOM_DASH_size].name        = "-size";          atoms[NS_ATOM_DASH_size].len = 5;
    atoms[NS_ATOM_ERROR].name            = "ERROR";          atoms[NS_ATOM_ERROR].len = 5;
    atoms[NS_ATOM_FILTER_RETURN].name    = "FILTER_RETURN";  atoms[NS_ATOM_FILTER_RETURN].len = 13;
    atoms[NS_ATOM_FORBIDDEN].name        = "FORBIDDEN";      atoms[NS_ATOM_FORBIDDEN].len = 9;
    atoms[NS_ATOM_IPv4].name             = "IPv4";           atoms[NS_ATOM_IPv4].len = 4;
    atoms[NS_ATOM_IPv6].name             = "IPv6";           atoms[NS_ATOM_IPv6].len = 4;
    atoms[NS_ATOM_OK].name               = "OK";             atoms[NS_ATOM_OK].len = 2;
    atoms[NS_ATOM_UNAUTHORIZED].name     = "UNAUTHORIZED";   atoms[NS_ATOM_UNAUTHORIZED].len = 12;
    atoms[NS_ATOM_absent].name           = "absent";         atoms[NS_ATOM_absent].len = 6;
    atoms[NS_ATOM_acceptTime].name       = "acceptTime";     atoms[NS_ATOM_acceptTime].len = 10;
    atoms[NS_ATOM_accesslog].name        = "accesslog";      atoms[NS_ATOM_accesslog].len = 9;
    atoms[NS_ATOM_accesslog_time].name   = "accesslog_time"; atoms[NS_ATOM_accesslog_time].len = 14;
    atoms[NS_ATOM_address].name          = "address";        atoms[NS_ATOM_address].len = 7;
    atoms[NS_ATOM_affinities].name       = "affinities";     atoms[NS_ATOM_affinities].len = 10;
    atoms[NS_ATOM_agreement].name        = "agreement";      atoms[NS_ATOM_agreement].len = 9;
    atoms[NS_ATOM_allocated_dynamic].name= "allocated_dynamic"; atoms[NS_ATOM_allocated_dynamic].len = 17;
    atoms[NS_ATOM_allocated_static].name = "allocated_static"; atoms[NS_ATOM_allocated_static].len = 16;
    atoms[NS_ATOM_alpn].name             = "alpn";           atoms[NS_ATOM_alpn].len = 4;
    atoms[NS_ATOM_anchor].name           = "anchor";         atoms[NS_ATOM_anchor].len = 6;
    atoms[NS_ATOM_argon2].name           = "argon2";         atoms[NS_ATOM_argon2].len = 6;
    atoms[NS_ATOM_assertions].name       = "assertions";     atoms[NS_ATOM_assertions].len = 10;
    atoms[NS_ATOM_at].name               = "at";             atoms[NS_ATOM_at].len = 2;
    atoms[NS_ATOM_authority].name        = "authority";      atoms[NS_ATOM_authority].len = 9;
    atoms[NS_ATOM_baseTypes].name        = "baseTypes";      atoms[NS_ATOM_baseTypes].len = 9;
    atoms[NS_ATOM_batchVersion].name     = "batchVersion";   atoms[NS_ATOM_batchVersion].len = 12;
    atoms[NS_ATOM_bits].name             = "bits";           atoms[NS_ATOM_bits].len = 4;
    atoms[NS_ATOM_body].name             = "body";           atoms[NS_ATOM_body].len = 4;
    atoms[NS_ATOM_body_chan].name        = "body_chan";      atoms[NS_ATOM_body_chan].len = 9;
    atoms[NS_ATOM_boundary].name         = "boundary";       atoms[NS_ATOM_boundary].len = 8;
    atoms[NS_ATOM_brotli].name           = "brotli";         atoms[NS_ATOM_brotli].len = 6;
    atoms[NS_ATOM_budget].name           = "budget";         atoms[NS_ATOM_budget].len = 6;
    atoms[NS_ATOM_bytes].name            = "bytes";          atoms[NS_ATOM_bytes].len = 5;
    atoms[NS_ATOM_callback].name         = "callback";       atoms[NS_ATOM_callback].len = 8;
    atoms[NS_ATOM_capabilities].name     = "capabilities";   atoms[NS_ATOM_capabilities].len = 12;
    atoms[NS_ATOM_channel].name          = "channel";        atoms[NS_ATOM_channel].len = 7;
    atoms[NS_ATOM_charset].name          = "charset";        atoms[NS_ATOM_charset].len = 7;
    atoms[NS_ATOM_checkpoint].name       = "checkpoint";     atoms[NS_ATOM_checkpoint].len = 10;
    atoms[NS_ATOM_cipher].name           = "cipher";         atoms[NS_ATOM_cipher].len = 6;
    atoms[NS_ATOM_ciphertext].name       = "ciphertext";     atoms[NS_ATOM_ciphertext].len = 10;
    atoms[NS_ATOM_clientcert].name       = "clientcert";     atoms[NS_ATOM_clientcert].len = 10;
    atoms[NS_ATOM_closed].name           = "closed";         atoms[NS_ATOM_closed].len = 6;
    atoms[NS_ATOM_closing].name          = "closing";        atoms[NS_ATOM_closing].len = 7;
    atoms[NS_ATOM_code].name             = "code";           atoms[NS_ATOM_code].len = 4;
    atoms[NS_ATOM_columns].name          = "columns";        atoms[NS_ATOM_columns].len = 7;
    atoms[NS_ATOM_compact_DASH_schema_DASH_lexical].name = "compact-schema-lexical"; atoms[NS_ATOM_compact_DASH_schema_DASH_lexical].len = 22;
    atoms[NS_ATOM_compatible].name       = "compatible";     atoms[NS_ATOM_compatible].len = 10;
    atoms[NS_ATOM_compiler].name         = "compiler";       atoms[NS_ATOM_compiler].len = 8;
    atoms[NS_ATOM_complete].name         = "complete";       atoms[NS_ATOM_complete].len = 8;
    atoms[NS_ATOM_condition].name        = "condition";      atoms[NS_ATOM_condition].len = 9;
    atoms[NS_ATOM_conversion].name       = "conversion";     atoms[NS_ATOM_conversion].len = 10;
    atoms[NS_ATOM_coverage].name         = "coverage";       atoms[NS_ATOM_coverage].len = 8;
    atoms[NS_ATOM_crv].name              = "crv";            atoms[NS_ATOM_crv].len = 3;
    atoms[NS_ATOM_currentaddr].name      = "currentaddr";    atoms[NS_ATOM_currentaddr].len = 11;
    atoms[NS_ATOM_curve].name            = "curve";          atoms[NS_ATOM_curve].len = 5;
    atoms[NS_ATOM_data].name             = "data";           atoms[NS_ATOM_data].len = 4;
    atoms[NS_ATOM_datetime_us].name      = "datetime_us";    atoms[NS_ATOM_datetime_us].len = 11;
    atoms[NS_ATOM_defaultport].name      = "defaultport";    atoms[NS_ATOM_defaultport].len = 11;
    atoms[NS_ATOM_description].name      = "description";    atoms[NS_ATOM_description].len = 11;
    atoms[NS_ATOM_device].name           = "device";         atoms[NS_ATOM_device].len = 6;
    atoms[NS_ATOM_diagnostic].name       = "diagnostic";     atoms[NS_ATOM_diagnostic].len = 10;
    atoms[NS_ATOM_diagnostics].name      = "diagnostics";    atoms[NS_ATOM_diagnostics].len = 11;
    atoms[NS_ATOM_digest].name           = "digest";         atoms[NS_ATOM_digest].len = 6;
    atoms[NS_ATOM_digests].name          = "digests";        atoms[NS_ATOM_digests].len = 7;
    atoms[NS_ATOM_dns].name              = "dns";            atoms[NS_ATOM_dns].len = 3;
    atoms[NS_ATOM_driver].name           = "driver";         atoms[NS_ATOM_driver].len = 6;
    atoms[NS_ATOM_duration_us].name      = "duration_us";    atoms[NS_ATOM_duration_us].len = 11;
    atoms[NS_ATOM_e].name                = "e";              atoms[NS_ATOM_e].len = 1;
    atoms[NS_ATOM_ec].name               = "ec";             atoms[NS_ATOM_ec].len = 2;
    atoms[NS_ATOM_ed25519].name          = "ed25519";        atoms[NS_ATOM_ed25519].len = 7;
    atoms[NS_ATOM_ed448].name            = "ed448";          atoms[NS_ATOM_ed448].len = 5;
    atoms[NS_ATOM_email].name            = "email";          atoms[NS_ATOM_email].len = 5;
    atoms[NS_ATOM_enabled].name          = "enabled";        atoms[NS_ATOM_enabled].len = 7;
    atoms[NS_ATOM_encoded_binary].name   = "encoded_binary"; atoms[NS_ATOM_encoded_binary].len = 14;
    atoms[NS_ATOM_endOffset].name        = "endOffset";      atoms[NS_ATOM_endOffset].len = 9;
    atoms[NS_ATOM_eof].name              = "eof";            atoms[NS_ATOM_eof].len = 3;
    atoms[NS_ATOM_error].name            = "error";          atoms[NS_ATOM_error].len = 5;
    atoms[NS_ATOM_errors].name           = "errors";         atoms[NS_ATOM_errors].len = 6;
    atoms[NS_ATOM_exception].name        = "exception";      atoms[NS_ATOM_exception].len = 9;
    atoms[NS_ATOM_excerpt].name          = "excerpt";        atoms[NS_ATOM_excerpt].len = 7;
    atoms[NS_ATOM_expire].name           = "expire";         atoms[NS_ATOM_expire].len = 6;
    atoms[NS_ATOM_expires].name          = "expires";        atoms[NS_ATOM_expires].len = 7;
    atoms[NS_ATOM_extendedFields].name   = "extendedFields"; atoms[NS_ATOM_extendedFields].len = 14;
    atoms[NS_ATOM_extraheaders].name     = "extraheaders";   atoms[NS_ATOM_extraheaders].len = 12;
    atoms[NS_ATOM_file].name             = "file";           atoms[NS_ATOM_file].len = 4;
    atoms[NS_ATOM_filename].name         = "filename";       atoms[NS_ATOM_filename].len = 8;
    atoms[NS_ATOM_filter].name           = "filter";         atoms[NS_ATOM_filter].len = 6;
    atoms[NS_ATOM_filterTime].name       = "filterTime";     atoms[NS_ATOM_filterTime].len = 10;
    atoms[NS_ATOM_fin].name              = "fin";            atoms[NS_ATOM_fin].len = 3;
    atoms[NS_ATOM_final].name            = "final";          atoms[NS_ATOM_final].len = 5;
    atoms[NS_ATOM_fingerprint].name      = "fingerprint";    atoms[NS_ATOM_fingerprint].len = 11;
    atoms[NS_ATOM_finishing].name        = "finishing";      atoms[NS_ATOM_finishing].len = 9;
    atoms[NS_ATOM_firstline].name        = "firstline";      atoms[NS_ATOM_firstline].len = 9;
    atoms[NS_ATOM_flags].name            = "flags";          atoms[NS_ATOM_flags].len = 5;
    atoms[NS_ATOM_format].name           = "format";         atoms[NS_ATOM_format].len = 6;
    atoms[NS_ATOM_formfallback].name     = "formfallback";   atoms[NS_ATOM_formfallback].len = 12;
    atoms[NS_ATOM_fragment].name         = "fragment";       atoms[NS_ATOM_fragment].len = 8;
    atoms[NS_ATOM_fragments].name        = "fragments";      atoms[NS_ATOM_fragments].len = 9;
    atoms[NS_ATOM_frame].name            = "frame";          atoms[NS_ATOM_frame].len = 5;
    atoms[NS_ATOM_framebuffer].name      = "framebuffer";    atoms[NS_ATOM_framebuffer].len = 11;
    atoms[NS_ATOM_from].name             = "from";           atoms[NS_ATOM_from].len = 4;
    atoms[NS_ATOM_group].name            = "group";          atoms[NS_ATOM_group].len = 5;
    atoms[NS_ATOM_gzip].name             = "gzip";           atoms[NS_ATOM_gzip].len = 4;
    atoms[NS_ATOM_handler].name          = "handler";        atoms[NS_ATOM_handler].len = 7;
    atoms[NS_ATOM_havedata].name         = "havedata";       atoms[NS_ATOM_havedata].len = 8;
    atoms[NS_ATOM_headersVersionNumber].name = "headersVersionNumber"; atoms[NS_ATOM_headersVersionNumber].len = 20;
    atoms[NS_ATOM_headersVersion].name   = "headersVersion"; atoms[NS_ATOM_headersVersion].len = 14;
    atoms[NS_ATOM_headers].name          = "headers";        atoms[NS_ATOM_headers].len = 7;
    atoms[NS_ATOM_hex].name              = "hex";            atoms[NS_ATOM_hex].len = 3;
    atoms[NS_ATOM_hmac].name             = "hmac";           atoms[NS_ATOM_hmac].len = 4;
    atoms[NS_ATOM_host].name             = "host";           atoms[NS_ATOM_host].len = 4;
    atoms[NS_ATOM_https].name            = "https";          atoms[NS_ATOM_https].len = 5;
    atoms[NS_ATOM_httpversion].name      = "httpversion";    atoms[NS_ATOM_httpversion].len = 11;
    atoms[NS_ATOM_id].name               = "id";             atoms[NS_ATOM_id].len = 2;
    atoms[NS_ATOM_inany].name            = "inany";          atoms[NS_ATOM_inany].len = 5;
    atoms[NS_ATOM_incomplete].name       = "incomplete";     atoms[NS_ATOM_incomplete].len = 10;
    atoms[NS_ATOM_inode].name            = "inode";          atoms[NS_ATOM_inode].len = 5;
    atoms[NS_ATOM_int32].name            = "int32";          atoms[NS_ATOM_int32].len = 5;
    atoms[NS_ATOM_int64].name            = "int64";          atoms[NS_ATOM_int64].len = 5;
    atoms[NS_ATOM_integer_decimal].name  = "integer_decimal"; atoms[NS_ATOM_integer_decimal].len = 15;
    atoms[NS_ATOM_ip].name               = "ip";             atoms[NS_ATOM_ip].len = 2;
    atoms[NS_ATOM_iso8859_DASH_1].name   = "iso8859-1";      atoms[NS_ATOM_iso8859_DASH_1].len = 9;
    atoms[NS_ATOM_issuer].name           = "issuer";         atoms[NS_ATOM_issuer].len = 6;
    atoms[NS_ATOM_kem].name              = "kem";            atoms[NS_ATOM_kem].len = 3;
    atoms[NS_ATOM_keytypes].name         = "keytypes";       atoms[NS_ATOM_keytypes].len = 8;
    atoms[NS_ATOM_libraryversion].name   = "libraryversion"; atoms[NS_ATOM_libraryversion].len = 14;
    atoms[NS_ATOM_location].name         = "location";       atoms[NS_ATOM_location].len = 8;
    atoms[NS_ATOM_major].name            = "major";          atoms[NS_ATOM_major].len = 5;
    atoms[NS_ATOM_malformed].name        = "malformed";      atoms[NS_ATOM_malformed].len = 9;
    atoms[NS_ATOM_maxConnections].name   = "maxConnections"; atoms[NS_ATOM_maxConnections].len = 14;
    atoms[NS_ATOM_maxLineBytes].name     = "maxLineBytes";   atoms[NS_ATOM_maxLineBytes].len = 12;
    atoms[NS_ATOM_maxentry].name         = "maxentry";       atoms[NS_ATOM_maxentry].len = 8;
    atoms[NS_ATOM_maxsize].name          = "maxsize";        atoms[NS_ATOM_maxsize].len = 7;
    atoms[NS_ATOM_method].name           = "method";         atoms[NS_ATOM_method].len = 6;
    atoms[NS_ATOM_minor].name            = "minor";          atoms[NS_ATOM_minor].len = 5;
    atoms[NS_ATOM_ml_DASH_dsa].name      = "ml-dsa";         atoms[NS_ATOM_ml_DASH_dsa].len = 6;
    atoms[NS_ATOM_ml_DASH_kem].name      = "ml-kem";         atoms[NS_ATOM_ml_DASH_kem].len = 6;
    atoms[NS_ATOM_module].name           = "module";         atoms[NS_ATOM_module].len = 6;
    atoms[NS_ATOM_n].name                = "n";              atoms[NS_ATOM_n].len = 1;
    atoms[NS_ATOM_name].name             = "name";           atoms[NS_ATOM_name].len = 4;
    atoms[NS_ATOM_naviserver_DOT_accesslog_DOT_scan].name = "naviserver.accesslog.scan"; atoms[NS_ATOM_naviserver_DOT_accesslog_DOT_scan].len = 25;
    atoms[NS_ATOM_notafter].name         = "notafter";       atoms[NS_ATOM_notafter].len = 8;
    atoms[NS_ATOM_notbefore].name        = "notbefore";      atoms[NS_ATOM_notbefore].len = 9;
    atoms[NS_ATOM_nr_dynamic].name       = "nr_dynamic";     atoms[NS_ATOM_nr_dynamic].len = 10;
    atoms[NS_ATOM_nr_static].name        = "nr_static";      atoms[NS_ATOM_nr_static].len = 9;
    atoms[NS_ATOM_ns_json].name          = "ns_json";        atoms[NS_ATOM_ns_json].len = 7;
    atoms[NS_ATOM_nslog_fields].name     = "nslog_fields";   atoms[NS_ATOM_nslog_fields].len = 12;
    atoms[NS_ATOM_nslog_timestamp].name  = "nslog_timestamp"; atoms[NS_ATOM_nslog_timestamp].len = 15;
    atoms[NS_ATOM_nullable].name         = "nullable";       atoms[NS_ATOM_nullable].len = 8;
    atoms[NS_ATOM_offset].name           = "offset";         atoms[NS_ATOM_offset].len = 6;
    atoms[NS_ATOM_okp].name              = "okp";            atoms[NS_ATOM_okp].len = 3;
    atoms[NS_ATOM_opcode].name           = "opcode";         atoms[NS_ATOM_opcode].len = 6;
    atoms[NS_ATOM_output].name           = "output";         atoms[NS_ATOM_output].len = 6;
    atoms[NS_ATOM_outputchan].name       = "outputchan";     atoms[NS_ATOM_outputchan].len = 10;
    atoms[NS_ATOM_oversized].name        = "oversized";      atoms[NS_ATOM_oversized].len = 9;
    atoms[NS_ATOM_parse].name            = "parse";          atoms[NS_ATOM_parse].len = 5;
    atoms[NS_ATOM_parseStatus].name      = "parseStatus";    atoms[NS_ATOM_parseStatus].len = 11;
    atoms[NS_ATOM_partial].name          = "partial";        atoms[NS_ATOM_partial].len = 7;
    atoms[NS_ATOM_patch].name            = "patch";          atoms[NS_ATOM_patch].len = 5;
    atoms[NS_ATOM_path].name             = "path";           atoms[NS_ATOM_path].len = 4;
    atoms[NS_ATOM_payload].name          = "payload";        atoms[NS_ATOM_payload].len = 7;
    atoms[NS_ATOM_payloadBytes].name     = "payloadBytes";   atoms[NS_ATOM_payloadBytes].len = 12;
    atoms[NS_ATOM_peer].name             = "peer";           atoms[NS_ATOM_peer].len = 4;
    atoms[NS_ATOM_peerAddress].name      = "peerAddress";    atoms[NS_ATOM_peerAddress].len = 11;
    atoms[NS_ATOM_pem].name              = "pem";            atoms[NS_ATOM_pem].len = 3;
    atoms[NS_ATOM_pending].name          = "pending";        atoms[NS_ATOM_pending].len = 7;
    atoms[NS_ATOM_phase].name            = "phase";          atoms[NS_ATOM_phase].len = 5;
    atoms[NS_ATOM_phaseTimingAvailable].name = "phaseTimingAvailable"; atoms[NS_ATOM_phaseTimingAvailable].len = 20;
    atoms[NS_ATOM_phaseTimingReason].name = "phaseTimingReason"; atoms[NS_ATOM_phaseTimingReason].len = 17;
    atoms[NS_ATOM_phrase].name           = "phrase";         atoms[NS_ATOM_phrase].len = 6;
    atoms[NS_ATOM_physicalLineCount].name = "physicalLineCount"; atoms[NS_ATOM_physicalLineCount].len = 17;
    atoms[NS_ATOM_pool].name             = "pool";           atoms[NS_ATOM_pool].len = 4;
    atoms[NS_ATOM_port].name             = "port";           atoms[NS_ATOM_port].len = 4;
    atoms[NS_ATOM_port].name             = "port";           atoms[NS_ATOM_port].len = 4;
    atoms[NS_ATOM_preparing].name        = "preparing";      atoms[NS_ATOM_preparing].len = 9;
    atoms[NS_ATOM_prefix].name           = "prefix";         atoms[NS_ATOM_prefix].len = 6;
    atoms[NS_ATOM_preload].name          = "preload";        atoms[NS_ATOM_preload].len = 7;
    atoms[NS_ATOM_present].name          = "present";        atoms[NS_ATOM_present].len = 7;
    atoms[NS_ATOM_proc].name             = "proc";           atoms[NS_ATOM_proc].len = 4;
    atoms[NS_ATOM_producer].name         = "producer";       atoms[NS_ATOM_producer].len = 8;
    atoms[NS_ATOM_proto].name            = "proto";          atoms[NS_ATOM_proto].len = 5;
    atoms[NS_ATOM_protocol].name         = "protocol";       atoms[NS_ATOM_protocol].len = 8;
    atoms[NS_ATOM_provider].name         = "provider";       atoms[NS_ATOM_provider].len = 8;
    atoms[NS_ATOM_proxied].name          = "proxied";        atoms[NS_ATOM_proxied].len = 7;
    atoms[NS_ATOM_public].name           = "public";         atoms[NS_ATOM_public].len = 6;
    atoms[NS_ATOM_query].name            = "query";          atoms[NS_ATOM_query].len = 5;
    atoms[NS_ATOM_queue].name            = "queue";          atoms[NS_ATOM_queue].len = 5;
    atoms[NS_ATOM_queueTime].name        = "queueTime";      atoms[NS_ATOM_queueTime].len = 9;
    atoms[NS_ATOM_queued].name           = "queued";         atoms[NS_ATOM_queued].len = 6;
    atoms[NS_ATOM_queues].name           = "queues";         atoms[NS_ATOM_queues].len = 6;
    atoms[NS_ATOM_quic].name             = "quic";           atoms[NS_ATOM_quic].len = 4;
    atoms[NS_ATOM_raw].name              = "raw";            atoms[NS_ATOM_raw].len = 3;
    atoms[NS_ATOM_readOffset].name       = "readOffset";     atoms[NS_ATOM_readOffset].len = 10;
    atoms[NS_ATOM_reading].name          = "reading";        atoms[NS_ATOM_reading].len = 7;
    atoms[NS_ATOM_ready].name            = "ready";          atoms[NS_ATOM_ready].len = 5;
    atoms[NS_ATOM_received].name         = "received";       atoms[NS_ATOM_received].len = 8;
    atoms[NS_ATOM_recordSource].name     = "recordSource";   atoms[NS_ATOM_recordSource].len = 12;
    atoms[NS_ATOM_recvbufsize].name      = "recvbufsize";    atoms[NS_ATOM_recvbufsize].len = 11;
    atoms[NS_ATOM_recverror].name        = "recverror";      atoms[NS_ATOM_recverror].len = 9;
    atoms[NS_ATOM_recvwait].name         = "recvwait";       atoms[NS_ATOM_recvwait].len = 8;
    atoms[NS_ATOM_referer].name          = "referer";        atoms[NS_ATOM_referer].len = 7;
    atoms[NS_ATOM_refinement].name       = "refinement";     atoms[NS_ATOM_refinement].len = 10;
    atoms[NS_ATOM_refinements].name      = "refinements";    atoms[NS_ATOM_refinements].len = 11;
    atoms[NS_ATOM_rejectOverrun].name    = "rejectOverrun";  atoms[NS_ATOM_rejectOverrun].len = 13;
    atoms[NS_ATOM_remaining_days].name   = "remaining_days"; atoms[NS_ATOM_remaining_days].len = 14;
    atoms[NS_ATOM_replybodysize].name    = "replybodysize";  atoms[NS_ATOM_replybodysize].len = 13;
    atoms[NS_ATOM_replylength].name      = "replylength";    atoms[NS_ATOM_replylength].len = 11;
    atoms[NS_ATOM_replysize].name        = "replysize";      atoms[NS_ATOM_replysize].len = 9;
    atoms[NS_ATOM_representation].name   = "representation"; atoms[NS_ATOM_representation].len = 14;
    atoms[NS_ATOM_representations].name  = "representations"; atoms[NS_ATOM_representations].len = 15;
    atoms[NS_ATOM_request].name          = "request";        atoms[NS_ATOM_request].len = 7;
    atoms[NS_ATOM_requestIdentifier].name = "requestIdentifier"; atoms[NS_ATOM_requestIdentifier].len = 17;
    atoms[NS_ATOM_requestLine].name      = "requestLine";    atoms[NS_ATOM_requestLine].len = 11;
    atoms[NS_ATOM_requestTime].name      = "requestTime";    atoms[NS_ATOM_requestTime].len = 11;
    atoms[NS_ATOM_requestlength].name    = "requestlength";  atoms[NS_ATOM_requestlength].len = 13;
    atoms[NS_ATOM_requests].name         = "requests";       atoms[NS_ATOM_requests].len = 8;
    atoms[NS_ATOM_required].name         = "required";       atoms[NS_ATOM_required].len = 8;
    atoms[NS_ATOM_requiresdigest].name   = "requiresdigest"; atoms[NS_ATOM_requiresdigest].len = 14;
    atoms[NS_ATOM_responseBytes].name    = "responseBytes";  atoms[NS_ATOM_responseBytes].len = 13;
    atoms[NS_ATOM_rows].name             = "rows";           atoms[NS_ATOM_rows].len = 4;
    atoms[NS_ATOM_rsa].name              = "rsa";            atoms[NS_ATOM_rsa].len = 3;
    atoms[NS_ATOM_run].name              = "run";            atoms[NS_ATOM_run].len = 3;
    atoms[NS_ATOM_runTime].name          = "runTime";        atoms[NS_ATOM_runTime].len = 7;
    atoms[NS_ATOM_running].name          = "running";        atoms[NS_ATOM_running].len = 7;
    atoms[NS_ATOM_runtimeVersionNumber].name = "runtimeVersionNumber"; atoms[NS_ATOM_runtimeVersionNumber].len = 20;
    atoms[NS_ATOM_runtimeVersion].name   = "runtimeVersion"; atoms[NS_ATOM_runtimeVersion].len = 14;
    atoms[NS_ATOM_safeOffset].name       = "safeOffset";     atoms[NS_ATOM_safeOffset].len = 10;
    atoms[NS_ATOM_san].name              = "san";            atoms[NS_ATOM_san].len = 3;
    atoms[NS_ATOM_schema].name           = "schema";         atoms[NS_ATOM_schema].len = 6;
    atoms[NS_ATOM_scrypt].name           = "scrypt";         atoms[NS_ATOM_scrypt].len = 6;
    atoms[NS_ATOM_seconds_decimal].name  = "seconds_decimal"; atoms[NS_ATOM_seconds_decimal].len = 15;
    atoms[NS_ATOM_secret].name           = "secret";         atoms[NS_ATOM_secret].len = 6;
    atoms[NS_ATOM_securityBits].name     = "securityBits";   atoms[NS_ATOM_securityBits].len = 12;
    atoms[NS_ATOM_securityCategory].name = "securityCategory"; atoms[NS_ATOM_securityCategory].len = 16;
    atoms[NS_ATOM_sendbodysize].name     = "sendbodysize";   atoms[NS_ATOM_sendbodysize].len = 12;
    atoms[NS_ATOM_sendbuffer].name       = "sendbuffer";     atoms[NS_ATOM_sendbuffer].len = 10;
    atoms[NS_ATOM_sendbufsize].name      = "sendbufsize";    atoms[NS_ATOM_sendbufsize].len = 11;
    atoms[NS_ATOM_senderror].name        = "senderror";      atoms[NS_ATOM_senderror].len = 9;
    atoms[NS_ATOM_sendwait].name         = "sendwait";       atoms[NS_ATOM_sendwait].len = 8;
    atoms[NS_ATOM_sent].name             = "sent";           atoms[NS_ATOM_sent].len = 4;
    atoms[NS_ATOM_serial].name           = "serial";         atoms[NS_ATOM_serial].len = 6;
    atoms[NS_ATOM_server].name           = "server";         atoms[NS_ATOM_server].len = 6;
    atoms[NS_ATOM_servername].name       = "servername";     atoms[NS_ATOM_servername].len = 10;
    atoms[NS_ATOM_signature].name        = "signature";      atoms[NS_ATOM_signature].len = 9;
    atoms[NS_ATOM_size_dynamic].name     = "size_dynamic";   atoms[NS_ATOM_size_dynamic].len = 12;
    atoms[NS_ATOM_size_static].name      = "size_static";    atoms[NS_ATOM_size_static].len = 11;
    atoms[NS_ATOM_skipped].name          = "skipped";        atoms[NS_ATOM_skipped].len = 7;
    atoms[NS_ATOM_slot].name             = "slot";           atoms[NS_ATOM_slot].len = 4;
    atoms[NS_ATOM_sm2].name              = "sm2";            atoms[NS_ATOM_sm2].len = 3;
    atoms[NS_ATOM_snapshotEnd].name      = "snapshotEnd";    atoms[NS_ATOM_snapshotEnd].len = 11;
    atoms[NS_ATOM_snapshot_DASH_end].name = "snapshot-end";   atoms[NS_ATOM_snapshot_DASH_end].len = 12;
    atoms[NS_ATOM_sock].name             = "sock";           atoms[NS_ATOM_sock].len = 4;
    atoms[NS_ATOM_source].name           = "source";         atoms[NS_ATOM_source].len = 6;
    atoms[NS_ATOM_spooled].name          = "spooled";        atoms[NS_ATOM_spooled].len = 7;
    atoms[NS_ATOM_sslversion].name       = "sslversion";     atoms[NS_ATOM_sslversion].len = 10;
    atoms[NS_ATOM_start].name            = "start";          atoms[NS_ATOM_start].len = 5;
    atoms[NS_ATOM_startTime].name        = "startTime";      atoms[NS_ATOM_startTime].len = 9;
    atoms[NS_ATOM_state].name            = "state";          atoms[NS_ATOM_state].len = 5;
    atoms[NS_ATOM_stats].name            = "stats";          atoms[NS_ATOM_stats].len = 5;
    atoms[NS_ATOM_status].name           = "status";         atoms[NS_ATOM_status].len = 6;
    atoms[NS_ATOM_storageBytes].name     = "storageBytes";   atoms[NS_ATOM_storageBytes].len = 12;
    atoms[NS_ATOM_subject].name          = "subject";        atoms[NS_ATOM_subject].len = 7;
    atoms[NS_ATOM_suffix].name           = "suffix";         atoms[NS_ATOM_suffix].len = 6;
    atoms[NS_ATOM_supported].name        = "supported";      atoms[NS_ATOM_supported].len = 9;
    atoms[NS_ATOM_suppressed].name       = "suppressed";     atoms[NS_ATOM_suppressed].len = 10;
    atoms[NS_ATOM_system_malloc].name    = "system_malloc";  atoms[NS_ATOM_system_malloc].len = 13;
    atoms[NS_ATOM_tag].name              = "tag";            atoms[NS_ATOM_tag].len = 3;
    atoms[NS_ATOM_tail].name             = "tail";           atoms[NS_ATOM_tail].len = 4;
    atoms[NS_ATOM_target].name           = "target";         atoms[NS_ATOM_target].len = 6;
    atoms[NS_ATOM_task].name             = "task";           atoms[NS_ATOM_task].len = 4;
    atoms[NS_ATOM_tcl].name              = "tcl";            atoms[NS_ATOM_tcl].len = 3;
    atoms[NS_ATOM_thread].name           = "thread";         atoms[NS_ATOM_thread].len = 6;
    atoms[NS_ATOM_threadName].name       = "threadName";     atoms[NS_ATOM_threadName].len = 10;
    atoms[NS_ATOM_time].name             = "time";           atoms[NS_ATOM_time].len = 4;
    atoms[NS_ATOM_timeout].name          = "timeout";        atoms[NS_ATOM_timeout].len = 7;
    atoms[NS_ATOM_timestamp].name        = "timestamp";      atoms[NS_ATOM_timestamp].len = 9;
    atoms[NS_ATOM_timingColumn].name     = "timingColumn";   atoms[NS_ATOM_timingColumn].len = 12;
    atoms[NS_ATOM_to].name               = "to";             atoms[NS_ATOM_to].len = 2;
    atoms[NS_ATOM_transaction].name      = "transaction";    atoms[NS_ATOM_transaction].len = 11;
    atoms[NS_ATOM_triples].name          = "triples";        atoms[NS_ATOM_triples].len = 7;
    atoms[NS_ATOM_truncated].name        = "truncated";      atoms[NS_ATOM_truncated].len = 9;
    atoms[NS_ATOM_trusted].name          = "trusted";        atoms[NS_ATOM_trusted].len = 7;
    atoms[NS_ATOM_tunnel].name           = "tunnel";         atoms[NS_ATOM_tunnel].len = 6;
    atoms[NS_ATOM_type].name             = "type";           atoms[NS_ATOM_type].len = 4;
    atoms[NS_ATOM_typed_DASH_triples_DASH_lexical].name = "typed-triples-lexical"; atoms[NS_ATOM_typed_DASH_triples_DASH_lexical].len = 21;
    atoms[NS_ATOM_unix_seconds_decimal].name = "unix_seconds_decimal"; atoms[NS_ATOM_unix_seconds_decimal].len = 20;
    atoms[NS_ATOM_unknown].name          = "unknown";        atoms[NS_ATOM_unknown].len = 7;
    atoms[NS_ATOM_unlimited].name        = "unlimited";      atoms[NS_ATOM_unlimited].len = 9;
    atoms[NS_ATOM_unprocessed].name      = "unprocessed";    atoms[NS_ATOM_unprocessed].len = 11;
    atoms[NS_ATOM_uri].name              = "uri";            atoms[NS_ATOM_uri].len = 3;
    atoms[NS_ATOM_url].name              = "url";            atoms[NS_ATOM_url].len = 3;
    atoms[NS_ATOM_user].name             = "user";           atoms[NS_ATOM_user].len = 4;
    atoms[NS_ATOM_userAgent].name        = "userAgent";      atoms[NS_ATOM_userAgent].len = 9;
    atoms[NS_ATOM_userinfo].name         = "userinfo";       atoms[NS_ATOM_userinfo].len = 8;
    atoms[NS_ATOM_verified].name         = "verified";       atoms[NS_ATOM_verified].len = 8;
    atoms[NS_ATOM_verifyresult].name     = "verifyresult";   atoms[NS_ATOM_verifyresult].len = 12;
    atoms[NS_ATOM_version].name          = "version";        atoms[NS_ATOM_version].len = 7;
    atoms[NS_ATOM_views].name            = "views";          atoms[NS_ATOM_views].len = 5;
    atoms[NS_ATOM_waiting].name          = "waiting";        atoms[NS_ATOM_waiting].len = 7;
    atoms[NS_ATOM_with_deprecated].name  = "with_deprecated"; atoms[NS_ATOM_with_deprecated].len = 15;
    atoms[NS_ATOM_workers].name          = "workers";        atoms[NS_ATOM_workers].len = 7;
    atoms[NS_ATOM_writing].name          = "writing";        atoms[NS_ATOM_writing].len = 7;
    atoms[NS_ATOM_x25519].name           = "x25519";         atoms[NS_ATOM_x25519].len = 6;
    atoms[NS_ATOM_x448].name             = "x448";           atoms[NS_ATOM_x448].len = 4;
    atoms[NS_ATOM_x].name                = "x";              atoms[NS_ATOM_x].len = 1;
    atoms[NS_ATOM_y].name                = "y";              atoms[NS_ATOM_y].len = 1;

    for (NsAtomId i = 0; i < (NsAtomId)NS_ATOM__CORE_MAX; i++) {
        atoms[i].ownedName = NS_FALSE;
    }
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomCoreInit --
 *
 *      Initialize the global atom registry with the built-in (core) atom
 *      specifications. Core atom ids are stable and correspond to the
 *      constants in the NsCoreAtomId enumeration. This function allocates
 *      the initial global atom metadata table (if needed), populates the
 *      core atom names and precomputed lengths, and marks core names as
 *      non-owned literals.
 *
 *      This function initializes the registry for optional startup-time
 *      registrations via NsAtomRegister(). After startup, the registry is
 *      typically closed via NsAtomSeal().
 *
 *      Note: This function initializes metadata only. Tcl_Obj instances for
 *      atoms are created lazily on a per-thread basis by NsAtomObj() to avoid
 *      sharing refcounted objects across threads.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Initializes the atom mutex, allocates and initializes the global atom
 *      metadata table, and resets initialization/seal state.
 *
 *----------------------------------------------------------------------
 */
void
NsAtomCoreInit(void)
{
    Ns_MutexInit(&atomLock);
    Ns_MutexSetName(&atomLock, "nsd:atoms");

    Ns_MutexLock(&atomLock);

    if (atomInited) {
        Ns_MutexUnlock(&atomLock);
        return;
    }
    atomInited = NS_TRUE;
    atomSealed = NS_FALSE;

    EnsureCapacity((NsAtomId)NS_ATOM__CORE_MAX);
    nAtoms = (NsAtomId)NS_ATOM__CORE_MAX;

    InitCoreAtomSpecs();

    Ns_MutexUnlock(&atomLock);
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomSeal --
 *
 *      Close the global atom registry and reject further dynamic atom
 *      registrations. This is intended to be called once startup is
 *      complete (e.g., after all modules have performed their optional
 *      NsAtomRegister() calls). After sealing, only read access via
 *      NsAtomObj() and NsAtomName() remains valid.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Sets the internal "sealed" flag. Subsequent calls to
 *      NsAtomRegister() will fail.
 *
 *----------------------------------------------------------------------
 */
void
NsAtomSeal(void)
{
    Ns_MutexLock(&atomLock);
    atomSealed = NS_TRUE;
    Ns_MutexUnlock(&atomLock);
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomSealed --
 *
 *      Report whether the global atom registry has been sealed. When
 *      sealed, no further dynamic atom registrations are permitted.
 *
 * Results:
 *      NS_TRUE when the registry is sealed, NS_FALSE otherwise.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
bool
NsAtomSealed(void)
{
    return atomSealed;
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomMax --
 *
 *      Return the current number of global atoms in the atom table,
 *      including the built-in core atoms and any atoms registered during
 *      startup. The valid id range for NsAtomObj() and NsAtomName() is
 *      [0 .. NsAtomMax()-1].
 *
 * Results:
 *      The current size of the global atom table.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
NsAtomId
NsAtomMax(void)
{
    return nAtoms;
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomShutdown --
 *
 *      Tear down the global atom registry and release resources owned by the
 *      atom subsystem. This function frees the global atom metadata table and
 *      releases any dynamically allocated atom names.
 *
 *      Atom Tcl_Obj instances are cached per thread and are not released here,
 *      because they are thread-owned. Per-thread atom objects are released via
 *      the registered thread-exit cleanup handler when a thread terminates; at
 *      process shutdown they are reclaimed by the OS.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Frees dynamically allocated atom names, frees the global atom metadata
 *      table, and resets internal state flags and counters.
 *
 *----------------------------------------------------------------------
 */
void
NsAtomShutdown(void)
{
    Ns_MutexLock(&atomLock);

    if (!atomInited) {
        Ns_MutexUnlock(&atomLock);
        return;
    }
    atomInited = NS_FALSE;
    atomSealed = NS_FALSE;

    for (NsAtomId i = 0; i < nAtoms; i++) {
        if (atoms[i].ownedName && atoms[i].name != NULL) {
            ns_free((char *)atoms[i].name);
            atoms[i].name = NULL;
            atoms[i].ownedName = NS_FALSE;
        }
        atoms[i].len = 0;
    }

    ns_free(atoms);
    atoms = NULL;
    nAtoms = 0;
    capAtoms = 0;

    Ns_MutexUnlock(&atomLock);
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomObj --
 *
 *      Return the Tcl_Obj representation associated with the specified atom
 *      id. To avoid concurrent reference count updates on shared Tcl objects,
 *      atom objects are created and cached per thread: the first request for a
 *      given id in a thread creates a Tcl string object from the atom's
 *      canonical name, increments its reference count, and stores it in the
 *      thread-local cache. Subsequent calls in the same thread return the
 *      cached object.
 *
 *      Callers must not modify or decrement the reference count of the
 *      returned object. Container operations (e.g., list/dict insertion)
 *      will take and release their own references as usual.
 *
 * Results:
 *      The Tcl_Obj corresponding to the atom id, or NULL if the id is out of
 *      range.
 *
 * Side effects:
 *      On first use of an atom id in a thread, may allocate/resize the
 *      thread-local cache, create a new Tcl_Obj, and increment its refcount.
 *
 *----------------------------------------------------------------------
 */
Tcl_Obj *
NsAtomObj(NsAtomId id)
{
    AtomTlsCache *c;

    assert((unsigned)id < (unsigned)nAtoms);

    c = GetTlsCache();
    EnsureTlsCapacity(c, nAtoms);

    if (c->objs[id] == NULL) {
        //Ns_Log(Notice, "DEBUG create AtomObj <%s>", atoms[id].name);
        c->objs[id] = Tcl_NewStringObj(atoms[id].name, atoms[id].len);
        Tcl_IncrRefCount(c->objs[id]);  /* permanent per-thread reference */
    }
    if (c->objs[id]->refCount != 1) {
        //Ns_Log(Notice, "DEBUG use AtomObj <%s> refCount %d", atoms[id].name, c->objs[id]->refCount );
        assert(c->objs[id]->refCount > 0);
    }

    return c->objs[id];
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomName --
 *
 *      Return the canonical string name associated with the specified
 *      global atom id. Optionally returns the precomputed string length
 *      via lenPtr when non-NULL.
 *
 *      The returned pointer refers to storage owned by the atom table
 *      (either a static literal for core atoms or heap-allocated storage
 *      for dynamically registered atoms) and must not be modified or
 *      freed by the caller.
 *
 * Results:
 *      The atom name as a NUL-terminated string, or NULL if the id is
 *      out of range. When lenPtr is non-NULL and the id is valid, *lenPtr
 *      receives the string length.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
const char *
NsAtomName(NsAtomId id, TCL_SIZE_T *lenPtr)
{
    if ((unsigned)id >= (unsigned)nAtoms) {
        return NULL;
    }
    if (lenPtr != NULL) {
        *lenPtr = atoms[id].len;
    }
    return atoms[id].name;
}


/*
 *----------------------------------------------------------------------
 *
 * FindAtomByName --
 *
 *      Perform a linear search over the global atom table to locate an
 *      atom with the specified name and length. Comparison is performed
 *      using the precomputed length and a byte-wise memory comparison.
 *
 *      This function is intended for use during startup when the total
 *      number of atoms is small. It does not use hashing and therefore
 *      runs in O(nAtoms) time.
 *
 * Results:
 *      The atom id of the matching entry, or -1 when no atom with the
 *      specified name exists.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static NsAtomId
FindAtomByName(const char *name, TCL_SIZE_T len)
{
    for (NsAtomId i = 0; i < nAtoms; i++) {
        if (atoms[i].len == len && memcmp(atoms[i].name, name, (size_t)len) == 0) {
            return i;
        }
    }
    return -1;
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomRegister --
 *
 *      Register a new global atom during startup by appending it to the
 *      global atom registry. If an atom with the specified name already
 *      exists, its existing id is returned. Otherwise, a new atom entry is
 *      created and assigned the next free id.
 *
 *      Registration is only permitted after initialization and before the
 *      registry has been sealed via NsAtomSeal(). Attempts to register atoms
 *      after sealing fail.
 *
 *      This function stores only the atom's canonical name and its length in
 *      the global metadata table. The name is copied into owned storage for
 *      dynamically registered atoms. Tcl_Obj instances are not created here;
 *      they are created lazily on a per-thread basis by NsAtomObj().
 *
 * Results:
 *      NS_OK on success (whether newly created or already existing),
 *      NS_ERROR when registration is not permitted or initialization has
 *      not occurred.
 *
 * Side effects:
 *      May grow the global atom metadata table, allocate memory for the atom
 *      name, and update internal bookkeeping.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
NsAtomRegister(const char *name, TCL_SIZE_T len, NsAtomId *idPtr)
{
    Ns_ReturnCode rc = NS_OK;

    Ns_MutexLock(&atomLock);

    if (!atomInited || atomSealed) {
        rc = NS_ERROR;
        goto done;
    }

    if (len < 0) {
        len = (TCL_SIZE_T)strlen(name);
    }

    {
        NsAtomId existing = FindAtomByName(name, len);
        if (existing >= 0) {
            *idPtr = existing;
            goto done;
        }
    }

    EnsureCapacity(nAtoms + 1);

    /*
     * Store a NUL-terminated owned copy for dynamically registered atoms.
     */
    {
        char *copy = (char *)ns_malloc((size_t)len + 1u);
        memcpy(copy, name, (size_t)len);
        copy[len] = '\0';

        atoms[nAtoms].name      = copy;
        atoms[nAtoms].len       = len;
        atoms[nAtoms].ownedName = NS_TRUE;

        *idPtr = nAtoms;
        nAtoms++;
    }

done:
    Ns_MutexUnlock(&atomLock);
    return rc;
}


/*
 *----------------------------------------------------------------------
 *
 * NsAtomsInit --
 *
 *      Initialize a module-local vector of atom ids from an array of
 *      NsAtomSpec entries. For each spec entry, either an existing global
 *      atom id is copied (when globalId >= 0), or the provided literal is
 *      registered in the global atom table and the resulting id is stored
 *      in the output vector.
 *
 *      The resulting ids can be passed to NsAtomObj() to obtain a
 *      per-thread Tcl_Obj representation. This keeps Tcl_Obj ownership
 *      local to the calling thread and avoids sharing Tcl objects across
 *      Tcl interpreters or connection threads.
 *
 * Results:
 *      NS_OK on success, NS_ERROR if a referenced global atom id is
 *      invalid or a module-local atom cannot be registered.
 *
 * Side effects:
 *      May register new atom names in the global atom table. Does not
 *      create Tcl_Obj values directly; Tcl_Obj instances are created
 *      lazily by NsAtomObj() in the current thread.
 *
 *----------------------------------------------------------------------
 */

Ns_ReturnCode
NsAtomsInit(const NsAtomSpec *specs, size_t nSpecs, NsAtomId *outIds)
{
    size_t i;

    NS_NONNULL_ASSERT(specs != NULL);
    NS_NONNULL_ASSERT(outIds != NULL);

    for (i = 0u; i < nSpecs; i++) {
        NsAtomId     id;

        if (specs[i].globalId >= 0) {
            id = (NsAtomId)specs[i].globalId;

            if ((unsigned)id >= (unsigned)nAtoms) {
                return NS_ERROR;
            }

        } else {
            Ns_ReturnCode status;
            const char   *name = specs[i].name;
            TCL_SIZE_T    len = specs[i].len;

            if (name == NULL) {
                return NS_ERROR;
            }

            if (len < 0) {
                len = (TCL_SIZE_T)strlen(name);
            }

            status = NsAtomRegister(name, len, &id);
            if (status != NS_OK) {
                return NS_ERROR;
            }
        }

        outIds[i] = id;
    }

    return NS_OK;
}

/*
 *----------------------------------------------------------------------
 *
 * NsAtomsFreeOwned --
 *
 *      Decrement the reference counts of module-owned Tcl_Obj instances
 *      previously created by NsAtomsInit(). Only entries whose spec has
 *      globalId < 0 are decremented; references to shared global atoms
 *      are left untouched.
 *
 *      This function is intended to be called during module shutdown
 *      or cleanup to properly release module-owned atom objects.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Decrements reference counts of module-owned Tcl_Obj instances
 *      and clears the corresponding output vector entries.
 *
 *----------------------------------------------------------------------
 */
void
NsAtomsFreeOwned(const NsAtomSpec *specs, size_t nSpecs, Tcl_Obj **atomsVec)
{
    for (size_t i = 0; i < nSpecs; i++) {
        if (specs[i].globalId < 0 && atomsVec[i] != NULL) {
            Tcl_DecrRefCount(atomsVec[i]);
            atomsVec[i] = NULL;
        }
    }
}

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 78
 * indent-tabs-mode: nil
 * End:
 */
