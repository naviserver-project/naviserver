/*
 * The contents of this file are subject to the Mozilla Public License
 * Version 1.1 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * http://mozilla.org/.
 *
 * Software distributed under the License is distributed on an "AS IS"
 * basis, WITHOUT WARRANTY OF ANY KIND, either express or implied. See
 * the License for the specific language governing rights and limitations
 * under the License.
 *
 * The Original Code is AOLserver Code and related documentation
 * distributed by AOL.
 *
 * The Initial Developer of the Original Code is America Online,
 * Inc. Portions created by AOL are Copyright (C) 1999 America Online,
 * Inc. All Rights Reserved.
 *
 * Alternatively, the contents of this file may be used under the terms
 * of the GNU General Public License (the "GPL"), in which case the
 * provisions of GPL are applicable instead of those above.  If you wish
 * to allow use of your version of this file only under the terms of the
 * GPL and not to allow others to use your version of this file under the
 * License, indicate your decision by deleting the provisions above and
 * replace them with the notice and other provisions required by the GPL.
 * If you do not delete the provisions above, a recipient may use your
 * version of this file under either the License or the GPL.
 */

/*
 * tls.c --
 *
 *      Support for OpenSSL support (SSL and TLS), mostly for HTTPS
 */

#include "nsd.h"

static void ReportError(Tcl_Interp *interp, const char *fmt, ...)
    NS_GNUC_NONNULL(2) NS_GNUC_PRINTF(2,3);

/*
 *----------------------------------------------------------------------
 *
 * ReportError --
 *
 *      Error reporting function for this file.  The function has the
 *      fprintf interface (format string plus arguments) and leaves an
 *      error message in the interpreter's result object, when an
 *      interpreter is provided. Otherwise, it outputs a warning to
 *      the system log.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Error reporting.
 *
 *----------------------------------------------------------------------
 */
static void
ReportError(Tcl_Interp *interp, const char *fmt, ...)
{
    va_list     ap;
    Tcl_DString ds;

    NS_NONNULL_ASSERT(fmt != NULL);

    Tcl_DStringInit(&ds);
    va_start(ap, fmt);
    Ns_DStringVPrintf(&ds, fmt, ap);
    va_end(ap);
    if (interp != NULL) {
        Tcl_DStringResult(interp, &ds);
    } else {
        Ns_Log(Warning, "%s", ds.string);
        Tcl_DStringFree(&ds);
    }
}

#ifdef HAVE_OPENSSL_EVP_H
# include "nsopenssl.h"
# include <openssl/ssl.h>
# include <openssl/err.h>
# include <openssl/x509v3.h>

/*
 * OpenSSL < 0.9.8f does not have SSL_set_tlsext_host_name() In some
 * versions, this function is defined as a macro, on some versions as
 * a library call, which complicates detection via m4.
 */
# if OPENSSL_VERSION_NUMBER > 0x00908070
#  define HAVE_SSL_set_tlsext_host_name 1
# endif

# ifndef HAVE_OPENSSL_PRE_1_1
#  define OPENSSL_HAVE_DH_AUTO
#  define OPENSSL_HAVE_READ_BUFFER_LEN
# endif

# ifndef HAVE_X509_STORE_CTX_GET_OBJ_BY_SUBJECT
#  define OPENSSL_NO_OCSP 1
# endif

# ifndef OPENSSL_NO_OCSP
#  include <openssl/ocsp.h>
# endif

# ifndef OPENSSL_NO_OCSP
/*
 * Structure passed to cert status callback
 */
typedef struct {
    int            timeout;
    //char          *respin;     /* File to load OCSP Response from (or NULL if no file) */
    int            verbose;
    OCSP_RESPONSE *resp;
    Ns_Time        expire;
} SSLCertStatusArg;

static SSLCertStatusArg sslCertStatusArg;
# endif

/*
 * OpenSSL callback functions.
 */
static int SSL_serverNameCB(SSL *ssl, int *al, void *arg);
static int SSLPassword(char *buf, int num, int rwflag, void *userdata);
# ifdef HAVE_OPENSSL_PRE_1_1
static void SSL_infoCB(const SSL *ssl, int where, int ret);
# endif

#ifndef OPENSSL_HAVE_DH_AUTO
static DH *SSL_dhCB(SSL *ssl, int isExport, int keyLength);
#endif

# ifndef OPENSSL_NO_OCSP
static int SSL_cert_statusCB(SSL *ssl, void *arg);

/*
 * Local functions defined in this file
 */
static Ns_ReturnCode
PartialTimeout(const Ns_Time *endTimePtr, Ns_Time *diffPtr, Ns_Time *defaultPartialTimeoutPtr,
               Ns_Time **partialTimeoutPtrPtr)
    NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2) NS_GNUC_NONNULL(3) NS_GNUC_NONNULL(4);

static bool
OCSP_ResponseIsValid(OCSP_RESPONSE *resp, OCSP_CERTID *id)
    NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2);
# endif

static Ns_ReturnCode WaitFor(NS_SOCKET sock, unsigned int st, Ns_Time *timeoutPtr);

static void CertTableInit(void);
static void CertTableReload(void *UNUSED(arg));
static void CertTableAdd(const NS_TLS_SSL_CTX *ctx, const char *cert)  NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2);


# ifndef OPENSSL_NO_OCSP
static int OCSP_FromCacheFile(Tcl_DString *dsPtr, OCSP_CERTID *id, OCSP_RESPONSE **resp)
    NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2) NS_GNUC_NONNULL(3);

static OCSP_CERTID *OCSP_get_cert_id(const SSL *ssl, X509 *cert)
    NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2);

static int OCSP_computeResponse(SSL *ssl, const SSLCertStatusArg *srctx, OCSP_RESPONSE **resp)
    NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2) NS_GNUC_NONNULL(3);

static OCSP_RESPONSE *OCSP_FromAIA(OCSP_REQUEST *req, const char *aiaURL, int req_timeout)
    NS_GNUC_NONNULL(1) NS_GNUC_NONNULL(2);
#endif

# if !defined(HAVE_OPENSSL_PRE_1_1) && !defined(LIBRESSL_VERSION_NUMBER)
static void *NS_CRYPTO_malloc(size_t num, const char *UNUSED(file), int UNUSED(line)) NS_GNUC_MALLOC NS_ALLOC_SIZE1(1) NS_GNUC_RETURNS_NONNULL;
static void *NS_CRYPTO_realloc(void *addr, size_t num, const char *UNUSED(file), int UNUSED(line)) NS_ALLOC_SIZE1(2);
static void NS_CRYPTO_free(void *addr, const char *UNUSED(file), int UNUSED(line));
# endif


#ifndef OPENSSL_HAVE_DH_AUTO
/*
 *----------------------------------------------------------------------
 *
 * Include pre-generated DH parameters
 *
 *----------------------------------------------------------------------
 */
# ifndef HEADER_DH_H
#  include <openssl/dh.h>
# endif
static DH *get_dh512(void);
static DH *get_dh1024(void);

# if  defined(HAVE_OPENSSL_PRE_1_1) || defined(LIBRESSL_VERSION_NUMBER) && LIBRESSL_VERSION_NUMBER < 0x20700000L
/*
 *----------------------------------------------------------------------
 *
 * DH_set0_pqg --
 *
 *      Compatibility function for libressl < 2.7; DH_set0_pqg is used
 *      just by the Diffie-Hellman parameters in dhparams.h. Obsoleted
 *      by OPENSSL_HAVE_DH_AUTO.
 *
 * Results:
 *      Returns walways 1.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
DH_set0_pqg(DH *dh, BIGNUM *p, BIGNUM *q, BIGNUM *g)
{
    if ((dh->p == NULL && p == NULL) || (dh->g == NULL && g == NULL)) {
        return 0;
    }
    if (p != NULL) {
        BN_free(dh->p);
        dh->p = p;
    }
    if (q != NULL) {
        BN_free(dh->q);
        dh->q = q;
    }
    if (g != NULL) {
        BN_free(dh->g);
        dh->g = g;
    }
    return 1;
}
# endif /* LIBRESSL_VERSION_NUMBER */

#include "dhparams.h"

/*
 *----------------------------------------------------------------------
 * Callback implementations.
 *----------------------------------------------------------------------
 */

/*
 *----------------------------------------------------------------------
 *
 * SSL_dhCB --
 *
 *      OpenSSL callback used for ephemeral DH keys.
 *      Obsoleted by OPENSSL_HAVE_DH_AUTO.
 *
 * Results:
 *      Returns always 1.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static DH *
SSL_dhCB(SSL *ssl, int isExport, int keyLength) {
    NsSSLConfig *cfgPtr;
    DH          *key;
    SSL_CTX     *ctx;

    NS_NONNULL_ASSERT(ssl != NULL);

    ctx = SSL_get_SSL_CTX(ssl);

    Ns_Log(Debug, "SSL_dhCB: isExport %d keyLength %d", isExport, keyLength);
    cfgPtr = (NsSSLConfig *)SSL_CTX_get_app_data(ctx);
    assert(cfgPtr != NULL);

    switch (keyLength) {
    case 512:
        key = cfgPtr->dhKey512;
        break;

    case 1024:
        key = cfgPtr->dhKey1024;
        break;

    case 2048: NS_FALL_THROUGH; /* fall through */
    default:
        key = cfgPtr->dhKey2048;
        break;
    }
    Ns_Log(Debug, "SSL_dhCB: returns %p\n", (void *)key);
    return key;
}
#endif /* OPENSSL_HAVE_DH_AUTO */


#ifdef HAVE_OPENSSL_PRE_1_1
/*
 *----------------------------------------------------------------------
 *
 * SSL_infoCB --
 *
 *      OpenSSL callback used for renegotiation in earlier versions of
 *      OpenSSL.  The renegotiation issue was fixed in recent versions
 *      of OpenSSL, and the flag was removed, therefore, this function
 *      is just for compatibility with old version of OpenSSL (flag
 *      removed in OpenSSL 1.1.*).
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static void
SSL_infoCB(const SSL *ssl, int where, int UNUSED(ret)) {

    NS_NONNULL_ASSERT(ssl != NULL);

    if ((where & SSL_CB_HANDSHAKE_DONE)) {
        ssl->s3->flags |= SSL3_FLAGS_NO_RENEGOTIATE_CIPHERS;
    }
}
#endif

/*
 *----------------------------------------------------------------------
 *
 * SSL_serverNameCB --
 *
 *      OpenSSL callback used for server-ide server name indication
 *      (SNI). The callback is controlled by the driver option
 *      NS_DRIVER_SNI.
 *
 * Results:
 *      SSL_TLSEXT_ERR_NOACK or SSL_TLSEXT_ERR_OK.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
/*
 * ServerNameCallback for SNI
 */
static int
SSL_serverNameCB(SSL *ssl, int *al, void *UNUSED(arg))
{
    const char  *serverName;
    int          result = SSL_TLSEXT_ERR_NOACK;

    NS_NONNULL_ASSERT(ssl != NULL);

    serverName = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);

    if (serverName != NULL) {
        Ns_Sock  *sockPtr = (Ns_Sock*)SSL_get_app_data(ssl);
        Driver   *drvPtr;
        bool      doSNI;

        assert(sockPtr != NULL);

        drvPtr = (Driver *)(sockPtr->driver);
        doSNI = ((drvPtr->opts & NS_DRIVER_SNI) != 0u);

        /*
         * The default for *al is initialized by SSL_AD_UNRECOGNIZED_NAME = 112.
         * Find info about these codes via:
         *    fgrep -r --include=*.h 112 /usr/local/src/openssl/ | fgrep AD
         */
        Ns_Log(Debug, "SSL_serverNameCB got server name <%s> al %d doSNI %d",
               serverName, (al != NULL ? *al : 0), doSNI);

        /*
         * Perform lookup from host table only, when doSNI is true
         * (i.e. when per virtual server certificates weres specified.
         */
        if (doSNI) {
            Tcl_DString     ds;
            unsigned short  port = Ns_SockGetPort(sockPtr);
            NS_TLS_SSL_CTX *ctx;

            /*
             * The virtual host entries are specified canonically, via
             * host:port. Since the provided "serverName" is specified by the
             * client, we can't precompute the strings to save a few cycles.
             */
            Tcl_DStringInit(&ds);
            Ns_DStringPrintf(&ds, "%s:%hu", serverName, port);

            ctx = NsDriverLookupHostCtx(&ds, sockPtr->driver);

            Ns_Log(Debug, "SSL_serverNameCB lookup of <%s> location %s port %hu -> %p",
                   serverName, ds.string, port, (void*)ctx);

            /*
             * When the lookup succeeds, we have the alternate SSL_CTX
             * that we will use. Otherwise, do not acknowledge the
             * servername request.  Return the same value as when not
             * servername was provided (SSL_TLSEXT_ERR_NOACK).
             */
            if (ctx != NULL) {
                Ns_Log(Debug, "SSL_serverNameCB switches server context");
                SSL_set_SSL_CTX(ssl, ctx);
                result = SSL_TLSEXT_ERR_OK;
            }
            Tcl_DStringFree(&ds);
        }
    }

    return result;
}

#ifndef OPENSSL_NO_OCSP
static int SSL_cert_statusCB(SSL *ssl, void *arg)
{
    SSLCertStatusArg *srctx = arg;
    int               result = SSL_TLSEXT_ERR_ALERT_FATAL;
    OCSP_RESPONSE    *resp = NULL;
    unsigned char    *rspder = NULL;
    int               rspderlen;
    Ns_Time           now, diff;

    if (srctx->verbose) {
        Ns_Log(Notice, "cert_status: callback called");
    }

    Ns_GetTime(&now);
    /*
     * If there is a in-memory changed OCSP response, validate this if
     * necessary.
     */
    if (srctx->resp != NULL) {

        if (Ns_DiffTime(&srctx->expire, &now, &diff) < 0) {
            OCSP_CERTID *cert_id;
            bool         flush;

            Ns_Log(Notice, "cert_status: must validate OCSP response " NS_TIME_FMT " sec",
                    (int64_t) diff.sec, diff.usec);

            cert_id = OCSP_get_cert_id(ssl, SSL_get_certificate(ssl));
            if (cert_id == NULL) {
                Ns_Log(Warning, "cert_status: OCSP validation: certificate id is unknown");
                flush = NS_TRUE;
            } else {
                Ns_Log(Debug, "cert_status: CAN VALIDATE OCSP response");
                flush = !OCSP_ResponseIsValid(srctx->resp, cert_id);
            }
            if (flush) {
                Ns_Log(Debug, "cert_status: flush OCSP response");
                OCSP_RESPONSE_free(srctx->resp);
                srctx->resp = NULL;
            } else {
                /* TODO: provide a configurable re-check value */
                now.sec += 300;
                srctx->expire = now;
            }
        } else {
            Ns_Log(Debug, "cert_status: RECENT OCSP response, recheck in " NS_TIME_FMT " sec",
                    (int64_t) diff.sec, diff.usec);
        }
    }

    /*
     * If we have no in-memory cached OCSP response, fetch the value
     * either from the disk cache or from the URL provided via the DER
     * encoded OCSP request.
     *
     * In failure cases, avoid a too eager generation of error
     * messages in the logfile by performing also retries to obtain the
     * OCSP response based on the timeout.
     */

    if (srctx->resp == NULL
        && ((srctx->expire.sec == 0) || Ns_DiffTime(&srctx->expire, &now, &diff) < 0)
        ) {

        result = OCSP_computeResponse(ssl, srctx, &resp);
        /*
         * Sometimes a firewall blocks the access to an AIA server. In
         * this case, we cannot provide a stapling. In such cases,
         * behave just like without OCSP stapling.
         */
        if (unlikely(resp == NULL)) {
            /*
             * We got no response.
             */
            Ns_Log(Debug, "We got no response, result %d", result);
        } else {
            /*
             * We got a response.
             */
            if (result != SSL_TLSEXT_ERR_OK) {
                OCSP_RESPONSE_free(resp);
                goto err;
            }
            /*
             * Perform in-memory caching of the OCSP_RESPONSE.
             */
            srctx->resp = resp;
            /*
             * Avoid Ns_GetTime() on every invocation.
             */
        }
        Ns_GetTime(&now);
        /* TODO: provide a configurable re-check value */
        now.sec += 300;
        srctx->expire = now;
    } else {
        resp = srctx->resp;
    }

    if (resp != NULL) {
        rspderlen = i2d_OCSP_RESPONSE(resp, &rspder);

        Ns_Log(Debug, "cert_status: callback returns OCSP_RESPONSE with length %d", rspderlen);
        if (rspderlen <= 0) {
            if (resp != NULL) {
                OCSP_RESPONSE_free(resp);
                srctx->resp = NULL;
            }
            goto err;
        }
        SSL_set_tlsext_status_ocsp_resp(ssl, rspder, rspderlen);
        if (srctx->verbose) {
            Ns_Log(Notice, "cert_status: OCSP response sent to client");
            //OCSP_RESPONSE_print(bio_err, resp, 2);
        }
        result = SSL_TLSEXT_ERR_OK;
    } else {
        /*
         * We could not find a cached result or a response from the
         * AIA. We cannot perform staping, but we still do not want to
         * cancel the request fully. We have to cancel the previous
         * error from the OCSP validity check, otherwise OpenSSL will
         * cancel the request with:
         * "routines:OCSP_check_validity:status expired"
         */
        result = SSL_TLSEXT_ERR_NOACK;

        ERR_clear_error();
        Ns_Log(Notice, "cert_status: OCSP cannot validate the certificate");
    }

 err:
    if (result != SSL_TLSEXT_ERR_OK) {
        //ERR_print_errors(bio_err);
    }

    //OCSP_RESPONSE_free(resp);
    Ns_Log(Debug, "SSL_cert_statusCB returns result %d", result);
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * OCSP_get_cert_id --
 *
 *      Extract OCSP_CERTID from the provided certificate via the OpenSSL
 *      certificate store. This function requires a properly initialiized
 *      certificate store containing the full certificate chain.
 *
 * Results:
 *      OCSP_CERTID pointer or NULL in cases of failure.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static OCSP_CERTID *
OCSP_get_cert_id(const SSL *ssl, X509 *cert)
{
    X509_STORE_CTX *store_ctx;
    OCSP_CERTID    *result = NULL;

    NS_NONNULL_ASSERT(ssl != NULL);
    NS_NONNULL_ASSERT(cert != NULL);

    store_ctx = X509_STORE_CTX_new();
    if (store_ctx == NULL
        || (!X509_STORE_CTX_init(store_ctx,
                                 SSL_CTX_get_cert_store(SSL_get_SSL_CTX(ssl)),
                                 NULL, NULL))) {
        Ns_Log(Error, "cert_status: cannot initialize certificate storage context");

    } else {
        X509        *issuer;
        X509_OBJECT *x509_obj;
        int          rc = X509_STORE_CTX_get1_issuer(&issuer, store_ctx, cert);

        if (rc == -1) {
            Ns_Log(Warning, "cert_status: can't retrieve issuer of certificate");

        } else if (rc == 0) {
            Ns_Log(Warning, "cert_status: OCSP stapling ignored, "
                   "issuer certificate not found");
        }

        x509_obj = X509_STORE_CTX_get_obj_by_subject(store_ctx, X509_LU_X509,
                                            X509_get_issuer_name(cert));
        if (x509_obj == NULL) {
            Ns_Log(Warning, "cert_status: Can't retrieve issuer certificate");

        } else {
            result = OCSP_cert_to_id(NULL, cert, X509_OBJECT_get0_X509(x509_obj));
            X509_OBJECT_free(x509_obj);
        }
    }

    if (store_ctx != NULL) {
        X509_STORE_CTX_free(store_ctx);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * OCSP_ResponseIsValid --
 *
 *      Check the validity of a OCSP response. This test includes
 *      checks of expiration dates.
 *
 * Results:
 *      Boolean value.
 *
 * Side effects:
 *      In case of failures of validity checks, warnings are written
 *      to the system log.
 *
 *----------------------------------------------------------------------
 */
static bool
OCSP_ResponseIsValid(OCSP_RESPONSE *resp, OCSP_CERTID *id)
{
    int                   n;
    bool                  result;
    OCSP_BASICRESP       *basic;
    ASN1_GENERALIZEDTIME *thisupdate, *nextupdate;

    NS_NONNULL_ASSERT(resp != NULL);
    NS_NONNULL_ASSERT(id != NULL);

    basic = OCSP_response_get1_basic(resp);
    if (basic == NULL) {
        Ns_Log(Warning, "OCSP cache file is invalid (no basic)");
        result = NS_FALSE;
    } else if (OCSP_resp_find_status(basic, id, &n, NULL, NULL,
                                     &thisupdate, &nextupdate) != 1) {
        Ns_Log(Warning, "OCSP cache file is invalid (no dates)");
        result = NS_FALSE;
    } else {
        result = (OCSP_check_validity(thisupdate, nextupdate,
                                      300 /*MAX_VALIDITY_PERIOD*/,
                                      -1 /* status_age, additional check
                                            not performed.*/) == 1);
        Ns_Log(Notice, "OCSP cache file is valid (expiry): %d", result);
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * OCSP_FromCacheFile --
 *
 *      Try to load OCSP_RESPONSE from cache file.
 *
 * Results:
 *      A standard Tcl result (TCL_OK, TCL_CONTINUE, TCL_ERROR).
 *      TCL_CONTINUE means that there is no cache entry yet, but the
 *      filename of the cache file is returned in the first argument.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

static int
OCSP_FromCacheFile(Tcl_DString *dsPtr, OCSP_CERTID *id, OCSP_RESPONSE **resp)
{
    ASN1_INTEGER *pserial = NULL;
    int           result = TCL_ERROR;

    NS_NONNULL_ASSERT(dsPtr != NULL);
    NS_NONNULL_ASSERT(id != NULL);
    NS_NONNULL_ASSERT(resp != NULL);

    if (OCSP_id_get0_info(NULL, NULL, NULL, &pserial, id) != 0) {
        Tcl_DString outputBuffer;

        Tcl_DStringInit(&outputBuffer);
        Tcl_DStringSetLength(&outputBuffer, pserial->length*2 + 1);

        Ns_HexString(pserial->data, outputBuffer.string, pserial->length, NS_TRUE);
        /*
         * Check for the "logs" directory below NaviServer home.
         */
        if (Ns_HomePathExists("logs", (char *)0L)) {
            struct stat fileInfo;
            const char *fileName;

            /*
             * A result of TCL_CONTINUE or TCL_OK implies a computed filename
             * of the cache file in dsPtr;
             */
            Tcl_DStringAppend(&outputBuffer, ".der", 4);
            fileName = Ns_HomePath(dsPtr, "logs", "/", outputBuffer.string, (char *)0L);
            result = TCL_CONTINUE;

            if (Ns_Stat(dsPtr->string, &fileInfo)) {
                BIO *derbio;

                /*fprintf(stderr, "... file %s exists (%ld bytes)\n",
                  fileName, (long)fileInfo.st_size);*/
                Ns_Log(Notice, "OCSP cache file exists: %s", fileName);

                derbio = BIO_new_file(fileName, "rb");
                if (derbio == NULL) {
                    Ns_Log(Warning, "cert_status: Cannot open OCSP response file: %s", fileName);

                } else {

                    *resp = d2i_OCSP_RESPONSE_bio(derbio, NULL);
                    BIO_free(derbio);

                    if (*resp == NULL) {
                        Ns_Log(Warning, "cert_status: Error reading OCSP response file: %s", fileName);
                    } else if (OCSP_ResponseIsValid(*resp, id)) {
                        result = TCL_OK;
                    }
                }
            } else {
                Ns_Log(Warning, "OCSP cache file does not exist: %s", fileName);
                result = TCL_CONTINUE;
            }
        }
        Tcl_DStringFree(&outputBuffer);

    } else {
        Ns_Log(Warning, "cert_status: cannot obtain Serial Number from certificate");

    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * OCSP_computeResponse --
 *
 *      Get OCSP_RESPONSE either from a cache file or from the certificate
 *      issuing server via the DER encoded OCSP request. In case the disk
 *      lookup fails, but the request to the AIA server succeeds, the result
 *      is stored for caching in the filesystem.
 *
 * Results:
 *      OpenSSL return code. On success (when result == SSL_TLSEXT_ERR_OK),
 *      the OCSP_RESPONSE will be stored in the pointer passed-in as last
 *      argument.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static int
OCSP_computeResponse(SSL *ssl, const SSLCertStatusArg *srctx, OCSP_RESPONSE **resp)
{
    X509           *cert;
    OCSP_CERTID    *id;
    OCSP_REQUEST   *req = NULL;
    int             rc, result = SSL_TLSEXT_ERR_NOACK;
    Tcl_DString     cachedResponseFile;
    STACK_OF(OPENSSL_STRING) *aia = NULL; /* Authority Information Access (AIA) Extension */

    NS_NONNULL_ASSERT(ssl != NULL);
    NS_NONNULL_ASSERT(srctx != NULL);
    NS_NONNULL_ASSERT(resp != NULL);

    Tcl_DStringInit(&cachedResponseFile);

    cert = SSL_get_certificate(ssl);
    id = OCSP_get_cert_id(ssl, cert);
    if (id == NULL) {
        goto err;
    }

    aia = X509_get1_ocsp(cert);
    if (aia == NULL) {
        Ns_Log(Warning, "cert_status: cannot obtain URL for Authority Information Access (AIA), maybe self-signed?");
        goto err;
    }

    /*
     * Try to get the OCSP_RESPONSE from a cache file.
     */
    rc = OCSP_FromCacheFile(&cachedResponseFile, id, resp);
    if (rc == TCL_OK) {
        result = SSL_TLSEXT_ERR_OK;
        goto done;
    }

    req = OCSP_REQUEST_new();
    if (req == NULL || !OCSP_request_add0_id(req, id)) {
        goto err;

    } else {
        STACK_OF(X509_EXTENSION) *exts;
        int i;

        if (srctx->verbose) {
            Ns_Log(Notice, "cert_status: Authority Information Access (AIA) URL: %s",
                   sk_OPENSSL_STRING_value(aia, 0));
        }
        id = NULL;

        /*
         * Add extensions to the request.
         */
        SSL_get_tlsext_status_exts(ssl, &exts);
        for (i = 0; i < sk_X509_EXTENSION_num(exts); i++) {
            X509_EXTENSION *ext = sk_X509_EXTENSION_value(exts, i);

            if (!OCSP_REQUEST_add_ext(req, ext, -1)) {
                goto err;
            }
        }
        *resp = OCSP_FromAIA(req, sk_OPENSSL_STRING_value(aia, 0),
                             srctx->timeout);
        if (*resp == NULL) {
            Ns_Log(Warning, "cert_status: no OCSP response obtained");
            //result = SSL_TLSEXT_ERR_OK;
        } else {
            BIO        *derbio;
            const char *fileName = cachedResponseFile.string;

            /*
             * We have a valid OCSP response, save it in a disk cache file.
             */

            derbio = BIO_new_file(fileName, "wb");
            if (derbio == NULL) {
                Ns_Log(Warning, "cert_status: Cannot write to OCSP response file: %s", fileName);
            } else {
                i2d_OCSP_RESPONSE_bio(derbio, *resp);
                BIO_free(derbio);
            }

            result = SSL_TLSEXT_ERR_OK;
        }
        goto done;
    }

 err:
    result = SSL_TLSEXT_ERR_ALERT_FATAL;
 done:
    /*
     * If we parsed AIA we need to free
     */
    if (aia != NULL) {
        X509_email_free(aia);
    }
    OCSP_CERTID_free(id);
    OCSP_REQUEST_free(req);
    Tcl_DStringFree(&cachedResponseFile);

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * OCSP_FromAIA --
 *
 *      Get OCSP_RESPONSE from the certificate issuing server (Authority
 *      Information Access) via the DER encoded OCSP request.
 *
 * Results:
 *      OCSP_RESPONSE * or NULL in case of failure.
 *
 * Side effects:
 *      Issue HTTP/HTTPS request to the AIA server.
 *
 *----------------------------------------------------------------------
 */

static OCSP_RESPONSE *
OCSP_FromAIA(OCSP_REQUEST *req, const char *aiaURL, int req_timeout)
{
    OCSP_RESPONSE *rsp = NULL;
    int            derLength;

    NS_NONNULL_ASSERT(req != NULL);
    NS_NONNULL_ASSERT(aiaURL != NULL);

    Ns_Log(Notice, "OCSP_FromAIA url <%s> timeout %d", aiaURL, req_timeout);

    /*
     * We have already the OCSP request int *req with the ID to be queried
     * filled in.
     */

    derLength = i2d_OCSP_REQUEST(req, NULL);
    if (derLength <= 0) {
        Ns_Log(Error, "cert_status: invalid OCSP request size");

    } else {
        Tcl_DString dsBinary, dsBase64, dsCMD;
        unsigned char *ppout;
        size_t base64len;

        Tcl_DStringInit(&dsBinary);
        Tcl_DStringInit(&dsBase64);
        Tcl_DStringInit(&dsCMD);

        Tcl_DStringSetLength(&dsBinary, derLength + 1);
        ppout = (unsigned char *)dsBinary.string;
        derLength = i2d_OCSP_REQUEST(req, &ppout);

        /*
         * Append DER encoding of the OCSP request via URL-encoding of base64
         * encoding, as defined in https://tools.ietf.org/html/rfc6960#appendix-A
         */
        base64len = MAX(4, ((size_t)derLength * 4/3) + 4);
        Tcl_DStringSetLength(&dsBase64, (int)base64len);
        (void) Ns_Base64Encode((unsigned char *)dsBinary.string,
                               (size_t)derLength, dsBase64.string,
                               0, 0);
        Tcl_DStringAppend(&dsCMD, "ns_http run ", -1);
        Tcl_DStringAppend(&dsCMD, aiaURL, -1);

        /*
         * Append slash to URI if necessary.
         */
        if (dsCMD.string[dsCMD.length-1] != '/') {
            Tcl_DStringAppend(&dsCMD, "/", 1);
        }
        /*
         * Append URL encoded base64 encoding of OCSP.
         */
        Ns_UrlPathEncode(&dsCMD, dsBase64.string, NULL);

        {
            // maybe we can get an interpreter from the SSLContext, depending of being
            // able to pass Ns_Sock to callback, or to access it earlier via a push
            // into into the ocsp context
            Tcl_Interp *interp = Ns_TclAllocateInterp(nsconf.defaultServer);

            if (interp != NULL) {
                Tcl_Obj    *resultObj;
                Tcl_DString dsResult;

                Tcl_DStringInit(&dsResult);
                Ns_Log(Notice, "OCSP command: %s\n", dsCMD.string);

                if (Tcl_EvalEx(interp, dsCMD.string, dsCMD.length, 0) != TCL_OK) {
                    resultObj = Tcl_GetObjResult(interp);
                    Ns_Log(Error, "OCSP_REQUEST '%s' returned error '%s'", dsCMD.string, Tcl_GetString(resultObj));
                } else {
                    Tcl_Obj *statusObj = Tcl_NewStringObj("status", -1);
                    Tcl_Obj *bodyObj = Tcl_NewStringObj("body", -1);
                    Tcl_Obj *valueObj = NULL;
                    Ns_ReturnCode status;

                    resultObj = Tcl_GetObjResult(interp);
                    Tcl_IncrRefCount(resultObj);

                    if (Tcl_DictObjGet(interp, resultObj, statusObj, &valueObj) == TCL_OK
                        && valueObj != NULL
                        ) {
                        const char *stringValue =  Tcl_GetString(valueObj);
                        /*
                         * Check, if the HTTP status code starts with a '2'.
                         */
                        if (*stringValue == '2') {
                            status = NS_OK;
                        } else {
                            Ns_Log(Warning, "OCSP request returns status code %s from AIA %s",
                                   stringValue, dsCMD.string);
                            status = NS_ERROR;
                        }
                    } else {
                        Ns_Log(Warning, "OCSP_REQUEST: dict has no 'status' %s",
                               Tcl_GetString(resultObj));
                        status = NS_ERROR;
                    }
                    if (status == NS_OK) {
                        if (Tcl_DictObjGet(interp, resultObj, bodyObj, &valueObj) == TCL_OK) {
                            int                  length;
                            const unsigned char *bytes;

                            bytes = Tcl_GetByteArrayFromObj(valueObj, &length);
                            rsp = d2i_OCSP_RESPONSE(NULL, &bytes, length);
                        }
                    }
                    Tcl_DecrRefCount(resultObj);
                    Tcl_DecrRefCount(statusObj);
                    Tcl_DecrRefCount(bodyObj);

                }
                Ns_TclDeAllocateInterp(interp);
                Tcl_DStringFree(&dsResult);
            }
        }

        Tcl_DStringFree(&dsBinary);
        Tcl_DStringFree(&dsBase64);
        Tcl_DStringFree(&dsCMD);
    }

    return rsp;
}

#endif /* Of OPENSSL_NO_OCSP */

# if !defined(HAVE_OPENSSL_PRE_1_1) && !defined(LIBRESSL_VERSION_NUMBER)
static void *NS_CRYPTO_malloc(size_t num, const char *UNUSED(file), int UNUSED(line))
{
    return ns_malloc(num);
}
static void *NS_CRYPTO_realloc(void *addr, size_t num, const char *UNUSED(file), int UNUSED(line))
{
    return ns_realloc(addr, num);
}
static void NS_CRYPTO_free(void *addr, const char *UNUSED(file), int UNUSED(line))
{
    ns_free(addr);
}
# endif



/*
 *----------------------------------------------------------------------
 *
 * NsInitOpenSSL --
 *
 *      Library entry point for OpenSSL. This routine calls various
 *      initialization functions for OpenSSL. OpenSSL cannot be used
 *      before this function is called.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      Numerous inside OpenSSL.
 *
 *----------------------------------------------------------------------
 */

void
NsInitOpenSSL(void)
{
# ifdef HAVE_OPENSSL_EVP_H
    static int initialized = 0;

    if (!initialized) {
        /*
         * With the release of OpenSSL 1.1.0 the interface of
         * CRYPTO_set_mem_functions() changed. Before that, we could
         * register the ns_* malloc functions without change, later
         * the types received two additional arguments for debugging
         * (line and line number). With the advent of OpenSSL 3.0,
         * function prototypes were introduced CRYPTO_malloc_fn,
         * CRYPTO_realloc_fn and CRYPTO_free_fn.
         */
#  if defined(HAVE_OPENSSL_PRE_1_1) || defined(LIBRESSL_VERSION_NUMBER)
        CRYPTO_set_mem_functions(ns_malloc, ns_realloc, ns_free);
#  else
        CRYPTO_set_mem_functions(NS_CRYPTO_malloc, NS_CRYPTO_realloc, NS_CRYPTO_free);
#  endif
        /*
         * With OpenSSL 1.1.0 or above the OpenSSL library initializes
         * itself automatically.
         */
#  if OPENSSL_VERSION_NUMBER < 0x10100000L || defined(LIBRESSL_1_0_2)
        OpenSSL_add_all_algorithms();
        SSL_load_error_strings();
#   if OPENSSL_VERSION_NUMBER < 0x010100000 || defined(LIBRESSL_1_0_2)
        SSL_library_init();
#   endif
#  else
        OPENSSL_init_ssl(0, NULL);
#  endif
        initialized = 1;
        /*
         * We do not want to get this message when, e.g., the nsproxy
         * helper is started.
         */
        if (nsconf.argv0 != NULL) {
            Ns_Log(Notice, "%s initialized (pid %d)",
                   SSLeay_version(SSLEAY_VERSION), getpid());
        }

        CertTableInit();
    }
# endif
}



/*
 *----------------------------------------------------------------------
 *
 * Ns_TLS_CtxClientCreate --
 *
 *      Create and Initialize OpenSSL context
 *
 * Results:
 *      A standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

int
Ns_TLS_CtxClientCreate(Tcl_Interp *interp,
                       const char *cert, const char *caFile, const char *caPath, bool verify,
                       NS_TLS_SSL_CTX **ctxPtr)
{
    NS_TLS_SSL_CTX *ctx;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(ctxPtr != NULL);

    ctx = SSL_CTX_new(SSLv23_client_method());
    *ctxPtr = ctx;
    if (ctx == NULL) {
        char errorBuffer[256];

        Ns_TclPrintfResult(interp, "ctx init failed: %s", ERR_error_string(ERR_get_error(), errorBuffer));
        return TCL_ERROR;
    }

    SSL_CTX_set_default_verify_paths(ctx);
    if (caFile != NULL || caPath != NULL) {
        SSL_CTX_load_verify_locations(ctx, caFile, caPath);
    }
    SSL_CTX_set_verify(ctx, verify ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE|SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    if (cert != NULL) {
        if (SSL_CTX_use_certificate_chain_file(ctx, cert) != 1) {
            char errorBuffer[256];

            Ns_TclPrintfResult(interp, "certificate load error: %s",
                               ERR_error_string(ERR_get_error(), errorBuffer));
            goto fail;
        }

        if (SSL_CTX_use_PrivateKey_file(ctx, cert, SSL_FILETYPE_PEM) != 1) {
            Ns_TclPrintfResult(interp, "private key load error: %s", ERR_error_string(ERR_get_error(), NULL));
            goto fail;
        }
    }

    return TCL_OK;

 fail:
    SSL_CTX_free(ctx);
    *ctxPtr = NULL;

    return TCL_ERROR;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_TLS_CtxFree --
 *
 *      Free OpenSSL context
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

void
Ns_TLS_CtxFree(NS_TLS_SSL_CTX *ctx)
{
    NS_NONNULL_ASSERT(ctx != NULL);

    SSL_CTX_free(ctx);
}

/*
 *----------------------------------------------------------------------
 *
 * WaitFor --
 *
 *      Wait for the provided or default 10ms (currently hardcoded)
 *      for a state change on a socket.  This is used for handling
 *      OpenSSL's states SSL_ERROR_WANT_READ and SSL_ERROR_WANT_WRITE.
 *
 * Results:
 *      NS_OK, NS_ERROR, or NS_TIMEOUT.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
WaitFor(NS_SOCKET sock, unsigned int st, Ns_Time *timeoutPtr)
{
    Ns_Time timeout;
    if (timeoutPtr == NULL) {
        /* 10ms */
        timeout.sec = 0;
        timeout.usec = 10000;
        timeoutPtr = &timeout;
    }
    return Ns_SockTimedWait(sock, st, timeoutPtr);
}

static Ns_ReturnCode
PartialTimeout(const Ns_Time *endTimePtr, Ns_Time *diffPtr, Ns_Time *defaultPartialTimeoutPtr,
               Ns_Time **partialTimeoutPtrPtr)
{
    Ns_Time       now;
    Ns_ReturnCode result = NS_OK;

    Ns_GetTime(&now);
    if (Ns_DiffTime(endTimePtr, &now, diffPtr) > 0) {
        if (diffPtr->sec > defaultPartialTimeoutPtr->sec || diffPtr->usec > defaultPartialTimeoutPtr->usec) {
            *partialTimeoutPtrPtr = defaultPartialTimeoutPtr;
        } else {
            *partialTimeoutPtrPtr = diffPtr;
        }
        Ns_Log(Debug, "Ns_TLS_SSLConnect partial timeout " NS_TIME_FMT,
               (int64_t)(*partialTimeoutPtrPtr)->sec, (*partialTimeoutPtrPtr)->usec);
    } else {
        /* time is up */
        result = NS_TIMEOUT;
    }
    return result;
}



/*
 *----------------------------------------------------------------------
 *
 * TLSSetPeerName --
 *
 *      Configure the reference identity before the client handshake. DNS
 *      names are used for certificate verification and SNI; numeric addresses
 *      are checked against IP subjectAltNames and are never sent as SNI.
 *      An explicit -hostname supplies the reference identity instead of the
 *      connection address. Verification exceptions remain applicable.
 *
 * Results:
 *      NS_OK, or NS_ERROR with a Tcl error message. Missing identities and
 *      unavailable verification APIs fail closed when verification is enabled.
 *
 * Side effects:
 *      Sets verification parameters and, for DNS names, the SNI extension.
 *
 *----------------------------------------------------------------------
 */
static Ns_ReturnCode
TLSSetPeerName(Tcl_Interp *interp, SSL *ssl, const char *peerName)
{
    struct NS_SOCKADDR_STORAGE sa;
    bool                       numeric = NS_FALSE;
    Ns_ReturnCode              result = NS_OK;
    Tcl_DString                name;

    Tcl_DStringInit(&name);

    if (peerName != NULL && *peerName != '\0') {
        size_t length = strlen(peerName);
        char  *scope;

        /* URL parsers normally remove brackets; direct C/connchan callers may not. */
        if (length >= 2u && peerName[0] == '[' && peerName[length - 1u] == ']'
            && strchr(peerName, INTCHAR(':')) != NULL) {
            Tcl_DStringAppend(&name, peerName + 1, (int)(length - 2u));
        } else {
            Tcl_DStringAppend(&name, peerName, -1);
        }
        /* An IPv6 zone selects the interface, not the certificate identity. */
        scope = strchr(name.string, INTCHAR('%'));
        if (scope != NULL && strchr(name.string, INTCHAR(':')) != NULL) {
            Tcl_DStringSetLength(&name, (int)(scope - name.string));
        }
        peerName = name.string;
        numeric = ns_inet_pton((struct sockaddr *)&sa, peerName) > 0;
    }

    if ((SSL_get_verify_mode(ssl) & SSL_VERIFY_PEER) != 0) {
        if (peerName == NULL || *peerName == '\0') {
            Ns_TclPrintfResult(interp, "tls: certificate verification requires a peer hostname or IP address");
            result = NS_ERROR;
            goto done;
        }
        if (!numeric && NsHostnameIsNumericIP(peerName)) {
            Ns_TclPrintfResult(interp, "tls: invalid numeric peer identity '%s'", peerName);
            result = NS_ERROR;
            goto done;
        }
        if (!numeric && peerName[0] == '.') {
            /* OpenSSL treats a leading dot as a suffix match, not a DNS identity. */
            Ns_TclPrintfResult(interp, "tls: invalid DNS peer identity '%s'", peerName);
            result = NS_ERROR;
            goto done;
        }
# if defined(HAVE_X509_VERIFY_PARAM_SET1_HOST) && defined(HAVE_X509_VERIFY_PARAM_SET1_IP_ASC)
        {
            X509_VERIFY_PARAM *param = SSL_get0_param(ssl);
            int                rc;

            X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
            /* Do not inherit additional reference identities from the context. */
            (void)X509_VERIFY_PARAM_set1_host(param, NULL, 0u);
            (void)X509_VERIFY_PARAM_set1_ip(param, NULL, 0u);
            if (numeric) {
                rc = X509_VERIFY_PARAM_set1_ip_asc(param, peerName);
            } else {
                rc = X509_VERIFY_PARAM_set1_host(param, peerName, 0u);
            }
            if (rc != 1) {
                Ns_TclPrintfResult(interp, "tls: cannot set peer identity '%s' for certificate verification", peerName);
                result = NS_ERROR;
                goto done;
            }
        }
# else
        Ns_TclPrintfResult(interp, "tls: this TLS library does not support certificate hostname/IP verification");
        result = NS_ERROR;
        goto done;
# endif
    }

    if (peerName != NULL && *peerName != '\0' && !numeric) {
# if HAVE_SSL_set_tlsext_host_name
        Ns_Log(Debug, "tls: setting SNI hostname '%s'", peerName);
        if (SSL_set_tlsext_host_name(ssl, (void *)peerName) != 1) {
            Ns_Log(Warning, "tls: setting SNI hostname '%s' failed, value ignored", peerName);
        }
# endif
    }
 done:
    Tcl_DStringFree(&name);
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_TLS_SSLConnect --
 *
 *      Initialize a socket as ssl socket and wait until the socket is
 *      usable (is connected, handshake performed). The sni_hostname argument
 *      supplies the expected DNS name or numeric IP address. Only DNS names
 *      are sent as SNI. Verified connections require a nonempty identity.
 *
 * Results:
 *      NS_OK, NS_ERROR, or NS_TIMEOUT.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
Ns_ReturnCode
Ns_TLS_SSLConnect(Tcl_Interp *interp, NS_SOCKET sock, NS_TLS_SSL_CTX *ctx,
                  const char *sni_hostname, const Ns_Time *timeoutPtr,
                  NS_TLS_SSL **sslPtr)
{
    NS_TLS_SSL     *ssl;
    Ns_ReturnCode   result = NS_OK;
    Ns_Time         endTime, defaultPartialTimeout = { 0, 10000 }; /* 10ms */

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(ctx != NULL);
    NS_NONNULL_ASSERT(sslPtr != NULL);

    if (timeoutPtr != NULL) {
        Ns_GetTime(&endTime);
        Ns_IncrTime(&endTime, timeoutPtr->sec, timeoutPtr->usec);
    }

    ssl = SSL_new(ctx);
    *sslPtr = ssl;
    if (ssl == NULL) {
        Ns_TclPrintfResult(interp, "SSLCreate failed: %s", ERR_error_string(ERR_get_error(), NULL));
        result = NS_ERROR;

    } else {
        if (TLSSetPeerName(interp, ssl, sni_hostname) != NS_OK) {
            return NS_ERROR;
        }
        SSL_set_fd(ssl, sock);
        SSL_set_connect_state(ssl);

        for (;;) {
            int           sslRc, err;
            Ns_Time       timeout, *partialTimeoutPtr = NULL;

            Ns_Log(Debug, "ssl connect on sock %d", sock);
            sslRc = SSL_connect(ssl);
            err   = SSL_get_error(ssl, sslRc);
            //fprintf(stderr, "### ssl connect sock %d returned err %d\n", sock, err);

            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                if (timeoutPtr != NULL) {
                    /*
                     * Since there might be many WANT_READ or
                     * WANT_WRITE, we have to constantly check the
                     * remaining time and may adjust the partial
                     * timeout as well.
                     */
                    if (PartialTimeout(&endTime, &timeout, &defaultPartialTimeout, &partialTimeoutPtr) == NS_TIMEOUT) {
                        result = NS_TIMEOUT;
                        break;
                    }
                }
                (void) WaitFor(sock,
                               (unsigned int)(err == SSL_ERROR_WANT_READ ? NS_SOCK_READ : NS_SOCK_WRITE),
                               partialTimeoutPtr);
                continue;
            }
            break;
        }

        if (result == NS_OK && !SSL_is_init_finished(ssl)) {
            Ns_TclPrintfResult(interp, "ssl connect failed: %s", ERR_error_string(ERR_get_error(), NULL));
            result = NS_ERROR;
        } else {
            //const char *verifyString = X509_verify_cert_error_string(SSL_get_verify_result(ssl));
            //fprintf(stderr, "### SSL certificate verify: %s\n", verifyString);
        }
    }

    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * SSLPassword --
 *
 *      Get the SSL password from the console (used by the OpenSSLs
 *      default_passwd_cb)
 *
 * Results:
 *      Length of the password.
 *
 * Side effects:
 *      Password passed back in buf.
 *
 *----------------------------------------------------------------------
 */
static int
SSLPassword(char *buf, int num, int UNUSED(rwflag), void *UNUSED(userdata))
{
    const char *pwd;

    fprintf(stdout, "Enter SSL password:");
    pwd = fgets(buf, num, stdin);
    return (pwd != NULL ? (int)strlen(buf) : 0);
}

/*
 *----------------------------------------------------------------------
 *
 * NsSSLConfigNew --
 *
 *      Creates a new NsSSLConfig structure and sets standard
 *      configuration parameters ("deferaccept", "nodelay", and "verify").
 *
 * Results:
 *      Pointer to a new NsSSLConfig.
 *
 * Side effects:
 *      Allocating memory.
 *
 *----------------------------------------------------------------------
 */
NsSSLConfig *
NsSSLConfigNew(const char *path)
{
    NsSSLConfig *cfgPtr;

    cfgPtr = ns_calloc(1, sizeof(NsSSLConfig));
    cfgPtr->deferaccept = Ns_ConfigBool(path, "deferaccept", NS_FALSE);
    cfgPtr->nodelay = Ns_ConfigBool(path, "nodelay", NS_TRUE);
    cfgPtr->verify = Ns_ConfigBool(path, "verify", 0);
    return cfgPtr;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_TLS_CtxServerInit --
 *
 *      Read config information, create and initialize OpenSSL context.
 *
 * Results:
 *      A standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
int
Ns_TLS_CtxServerInit(const char *path, Tcl_Interp *interp,
                     unsigned int flags,
                     void *app_data,
                     NS_TLS_SSL_CTX **ctxPtr)
{
    int         result;
    const char *cert;

    cert = Ns_ConfigGetValue(path, "certificate");
    Ns_Log(Notice, "load certificate '%s' specified in section %s", cert, path);

    if (cert == NULL) {
        Ns_Log(Error, "nsssl: certificate parameter must be specified in the configuration file under %s", path);
        result = TCL_ERROR;
    } else {
        const char *ciphers, *ciphersuites, *protocols;

        ciphers      = Ns_ConfigGetValue(path, "ciphers");
        ciphersuites = Ns_ConfigGetValue(path, "ciphersuites");
        protocols    = Ns_ConfigGetValue(path, "protocols");

        Ns_Log(Debug, "Ns_TLS_CtxServerInit calls Ns_TLS_CtxServerCreate with app data %p",
               (void*) app_data);

        result = Ns_TLS_CtxServerCreate(interp, cert,
                                        NULL /*caFile*/, NULL /*caPath*/,
                                        Ns_ConfigBool(path, "verify", 0),
                                        ciphers, ciphersuites, protocols,
                                        ctxPtr);
        if (result == TCL_OK) {
            NsSSLConfig *cfgPtr;

            Ns_Log(Debug, "Ns_TLS_CtxServerInit ctx %p ctx app %p",
                   (void*)*ctxPtr, SSL_CTX_get_app_data(*ctxPtr));

            if (app_data == NULL) {
                /*
                 * Get the app_data from the SSL_CTX.
                 */
                app_data = SSL_CTX_get_app_data(*ctxPtr);
            }
            if (app_data == NULL) {
                /*
                 * Create new app_data (= NsSSLConfig).
                 *
                 * The app_data of SSL_CTX is cfgPtr (NsSSLConfig*),
                 * while the app_data of an SSL connection is the
                 * sockPtr (Ns_Sock*).
                 */
                cfgPtr = NsSSLConfigNew(path);
                cfgPtr->ctx = *ctxPtr;
                Ns_Log(Debug, "Ns_TLS_CtxServerInit created new app data %p for cert <%s> ctx %p",
                        (void*)cfgPtr, cert, (void*)(cfgPtr->ctx));
                app_data = (void *)cfgPtr;

                Ns_Log(Debug, "Ns_TLS_CtxServerInit set app data %p ctx %p for cert <%s>",
                       (void*) app_data, (void*)*ctxPtr, cert);
                SSL_CTX_set_app_data(*ctxPtr, app_data);
            }
#if !defined(OPENSSL_HAVE_DH_AUTO) || !defined(HAVE_OPENSSL_3)
            cfgPtr = (NsSSLConfig *)app_data;
#endif
            SSL_CTX_set_session_id_context(*ctxPtr, (const unsigned char *)&nsconf.pid, sizeof(pid_t));
            SSL_CTX_set_session_cache_mode(*ctxPtr, SSL_SESS_CACHE_SERVER);

#ifdef HAVE_OPENSSL_PRE_1_1
            SSL_CTX_set_info_callback(*ctxPtr, SSL_infoCB);
#endif

            SSL_CTX_set_options(*ctxPtr, SSL_OP_NO_SSLv2);
            SSL_CTX_set_options(*ctxPtr, SSL_OP_SINGLE_DH_USE);
            SSL_CTX_set_options(*ctxPtr, SSL_OP_DONT_INSERT_EMPTY_FRAGMENTS);
            SSL_CTX_set_options(*ctxPtr, SSL_OP_NO_SESSION_RESUMPTION_ON_RENEGOTIATION);

            /*
             * Prefer server ciphers to secure against BEAST attack.
             */
            SSL_CTX_set_options(*ctxPtr, SSL_OP_CIPHER_SERVER_PREFERENCE);
            /*
             * Disable compression to avoid CRIME attack.
             */
#ifdef SSL_OP_NO_COMPRESSION
            SSL_CTX_set_options(*ctxPtr, SSL_OP_NO_COMPRESSION);
#endif
            /*
             * Since EOF behavior of OpenSSL concerning EOF handling
             * changed, we could consider using
             *     SSL_OP_IGNORE_UNEXPECTED_EOF
             *
             * Other recent options to explore:
             *     SSL_MODE_ASYNC
             */

#ifdef OPENSSL_HAVE_READ_BUFFER_LEN
            /*
             * read_buffer_len is apparently just useful, when crypto
             * pipelining is set up. In general, the OpenSSL "dasync"
             * engine provides AES128-SHA based ciphers that have this
             * capability. However, these are so far for development
             * and test purposes only.
             *
             *  SSL_CTX_set_default_read_buffer_len(*ctxPtr, 65000);
             */
#endif

            /*
             * Obsolete since 1.1.0 but also supported in 3.0
             */
            SSL_CTX_set_options(*ctxPtr, SSL_OP_SSLEAY_080_CLIENT_DH_BUG);
            SSL_CTX_set_options(*ctxPtr, SSL_OP_TLS_D5_BUG);
            SSL_CTX_set_options(*ctxPtr, SSL_OP_TLS_BLOCK_PADDING_BUG);

            if ((flags & NS_DRIVER_SNI) != 0) {
                SSL_CTX_set_tlsext_servername_callback(*ctxPtr, SSL_serverNameCB);
                /* SSL_CTX_set_tlsext_servername_arg(cfgPtr->ctx, app_data); // not really needed */
            }
#ifdef OPENSSL_HAVE_DH_AUTO
            SSL_CTX_set_dh_auto(*ctxPtr, 1);
#else
            cfgPtr->dhKey512 = get_dh512();
            cfgPtr->dhKey1024 = get_dh1024();
            cfgPtr->dhKey2048 = get_dh2048();
            SSL_CTX_set_tmp_dh_callback(*ctxPtr, SSL_dhCB);
#endif

            {
                X509_STORE *storePtr;
                int rc;
                /*
                 * Initialize cert storage for the SSL_CTX; otherwise
                 * X509_STORE_CTX_get_* operations will fail.
                 */
#ifdef SSL_CTX_build_cert_chain
                if (SSL_CTX_build_cert_chain(*ctxPtr, 0) != 1) {
                    Ns_Log(Notice, "nsssl SSL_CTX_build_cert_chain failed");
                }
#endif
                storePtr = SSL_CTX_get_cert_store(*ctxPtr /*SSL_get_SSL_CTX(s)*/);
                Ns_Log(Debug, "nsssl:SSL_CTX_get_cert_store %p", (void*)storePtr);

                rc = X509_STORE_load_locations(storePtr, cert, NULL);
                Ns_Log(Debug, "nsssl:X509_STORE_load_locations %d", rc);
            }
#ifndef OPENSSL_NO_OCSP
            Ns_Log(Notice, "nsssl: activate OCSP stapling for %s -> %d",
                   path, Ns_ConfigBool(path, "ocspstapling", NS_FALSE));

            if (Ns_ConfigBool(path, "ocspstapling", NS_FALSE)) {

                memset(&sslCertStatusArg, 0, sizeof(sslCertStatusArg));
                sslCertStatusArg.timeout = -1;
                sslCertStatusArg.verbose = Ns_ConfigBool(path, "ocspstaplingverbose", NS_FALSE);

                SSL_CTX_set_tlsext_status_cb(*ctxPtr, SSL_cert_statusCB);
                SSL_CTX_set_tlsext_status_arg(*ctxPtr, &sslCertStatusArg);
            }
#endif

#if OPENSSL_VERSION_NUMBER > 0x00908070 && !defined(HAVE_OPENSSL_3) && !defined(OPENSSL_NO_EC)
            /*
             * Generate key for elliptic curve cryptography (potentially used
             * for Elliptic Curve Digital Signature Algorithm (ECDSA) and
             * Elliptic Curve Diffie-Hellman (ECDH).
             *
             * At least in OpenSSL3 secure re-negotiation is default.
             */
            {
                EC_KEY *ecdh = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);

                if (ecdh == NULL) {
                    Ns_Log(Error, "nsssl: Couldn't obtain ecdh parameters");
                    return TCL_ERROR;
                }
                SSL_CTX_set_options(cfgPtr->ctx, SSL_OP_SINGLE_ECDH_USE);
                if (SSL_CTX_set_tmp_ecdh(cfgPtr->ctx, ecdh) != 1) {
                    Ns_Log(Error, "nsssl: Couldn't set ecdh parameters");
                    return TCL_ERROR;
                }
                EC_KEY_free (ecdh);
            }
#endif
        }
    }
    return result;
}

/*
 *----------------------------------------------------------------------
 *
 * CertTableInit, CertTableAdd, CertTableReload --
 *
 *      Static API for reloading certificates upon SIGHUP.
 *
 * Results:
 *      None.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
static Tcl_HashTable certTable;
static void CertTableAdd(const NS_TLS_SSL_CTX *ctx, const char *cert)
{
    int            isNew    = 0;
    Tcl_HashEntry *hPtr;

    Ns_MasterLock();
    hPtr = Tcl_CreateHashEntry(&certTable, (char *)ctx, &isNew);
    if (isNew != 0) {
        /*
         * Keep a local copy of the certificate string in case the
         * passed-in value is volatile.
         */
        Tcl_SetHashValue(hPtr, ns_strdup(cert));
        Ns_Log(Debug, "CertTableAdd: sslCtx %p cert '%s'", (void *)ctx, cert);
    }
    Ns_MasterUnlock();
}

static void CertTableInit(void)
{
    Tcl_InitHashTable(&certTable, TCL_ONE_WORD_KEYS);
    Ns_RegisterAtSignal((Ns_Callback *)(ns_funcptr_t)CertTableReload, NULL);
}

static void CertTableReload(void *UNUSED(arg))
{
    Tcl_HashEntry  *hPtr;
    Tcl_HashSearch  search;

    Ns_MasterLock();
    hPtr = Tcl_FirstHashEntry(&certTable, &search);
    while (hPtr != NULL) {
        NS_TLS_SSL_CTX *ctx = Tcl_GetHashKey(&certTable, hPtr);
        const char     *cert = Tcl_GetHashValue(hPtr);

        Ns_Log(Notice, "CertTableReload: sslCtx %p cert '%s'", (void *)ctx, cert);

        /*
         * Reload certificate and private key
         */
        if (SSL_CTX_use_certificate_chain_file(ctx, cert) != 1) {
            Ns_Log(Warning, "certificate reload error: %s", ERR_error_string(ERR_get_error(), NULL));

        } else if (SSL_CTX_use_PrivateKey_file(ctx, cert, SSL_FILETYPE_PEM) != 1) {
            Ns_Log(Warning, "private key reload error: %s", ERR_error_string(ERR_get_error(), NULL));
        }

        hPtr = Tcl_NextHashEntry(&search);
    }
    Ns_MasterUnlock();
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_TLS_CtxServerCreate --
 *
 *      Create and Initialize OpenSSL context
 *
 * Results:
 *      A standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
int
Ns_TLS_CtxServerCreate(Tcl_Interp *interp,
                       const char *cert, const char *caFile, const char *caPath,
                       bool verify, const char *ciphers, const char *ciphersuites,
                       const char *protocols,
                       NS_TLS_SSL_CTX **ctxPtr)
{
    NS_TLS_SSL_CTX   *ctx;
    const SSL_METHOD *server_method;
    int rc;

    NS_NONNULL_ASSERT(ctxPtr != NULL);

#ifdef HAVE_OPENSSL_PRE_1_1
    server_method = SSLv23_server_method();
#else
    server_method = TLS_server_method();
#endif

    ctx = SSL_CTX_new(server_method);
    *ctxPtr = ctx;
    if (ctx == NULL) {
        ReportError(interp, "ssl ctx init failed: %s", ERR_error_string(ERR_get_error(), NULL));
        return TCL_ERROR;
    }

    if (cert == NULL && caFile == NULL) {
        ReportError(interp, "At least one of certificate or cafile must be specified!");
        goto fail;
    }

    if (ciphers != NULL) {
        rc = SSL_CTX_set_cipher_list(ctx, ciphers);
        if (rc == 0) {
            ReportError(interp, "ssl ctx invalid cipher list '%s': %s",
                        ciphers, ERR_error_string(ERR_get_error(), NULL));
            goto fail;
        }
    }

#if !defined(HAVE_OPENSSL_PRE_1_1) && defined(TLS1_3_VERSION) && !defined(OPENSSL_NO_TLS1_3)
    if (ciphersuites != NULL) {
        rc = SSL_CTX_set_ciphersuites(ctx, ciphersuites);
        if (rc == 0) {
            ReportError(interp, "ssl ctx invalid ciphersuites specification '%s': %s",
                        ciphersuites, ERR_error_string(ERR_get_error(), NULL));
        }
    }
#endif

    /*
     * Parse SSL protocols
     */
    {
        unsigned long n = SSL_OP_ALL;

        if (protocols != NULL) {
            if (strstr(protocols, "!SSLv2") != NULL) {
                n |= SSL_OP_NO_SSLv2;
                Ns_Log(Notice, "nsssl: disabling SSLv2");
            }
            if (strstr(protocols, "!SSLv3") != NULL) {
                n |= SSL_OP_NO_SSLv3;
                Ns_Log(Notice, "nsssl: disabling SSLv3");
            }
            if (strstr(protocols, "!TLSv1.0") != NULL) {
                n |= SSL_OP_NO_TLSv1;
                Ns_Log(Notice, "nsssl: disabling TLSv1.0");
            }
            if (strstr(protocols, "!TLSv1.1") != NULL) {
                n |= SSL_OP_NO_TLSv1_1;
                Ns_Log(Notice, "nsssl: disabling TLSv1.1");
            }
#ifdef SSL_OP_NO_TLSv1_2
            if (strstr(protocols, "!TLSv1.2") != NULL) {
                n |= SSL_OP_NO_TLSv1_2;
                Ns_Log(Notice, "nsssl: disabling TLSv1.2");
            }
#endif
#ifdef SSL_OP_NO_TLSv1_3
            if (strstr(protocols, "!TLSv1.3") != NULL) {
                n |= SSL_OP_NO_TLSv1_3;
                Ns_Log(Notice, "nsssl: disabling TLSv1.3");
            }
#endif
        }
        SSL_CTX_set_options(ctx, n);
    }

    SSL_CTX_set_default_verify_paths(ctx);
    SSL_CTX_load_verify_locations(ctx, caFile, caPath);
    SSL_CTX_set_verify(ctx, verify ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_mode(ctx, SSL_MODE_AUTO_RETRY);
    SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE|SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    SSL_CTX_set_default_passwd_cb(ctx, SSLPassword);

    if (cert != NULL) {
        /*
         * Load certificate and private key
         */
        if (SSL_CTX_use_certificate_chain_file(ctx, cert) != 1) {
            ReportError(interp, "certificate load error: %s", ERR_error_string(ERR_get_error(), NULL));
            goto fail;
        }

        if (SSL_CTX_use_PrivateKey_file(ctx, cert, SSL_FILETYPE_PEM) != 1) {
            ReportError(interp, "private key load error: %s", ERR_error_string(ERR_get_error(), NULL));
            goto fail;
        }
        /*
         * Remember ctx and certificate name for reloading.
         */
        CertTableAdd(ctx, cert);

#ifndef OPENSSL_HAVE_DH_AUTO
        /*
         * Get DH parameters from .pem file
         */
        {
            BIO *bio = BIO_new_file(cert, "r");
            DH  *dh  = PEM_read_bio_DHparams(bio, NULL, NULL, NULL);
            BIO_free(bio);

            if (dh != NULL) {
                if (SSL_CTX_set_tmp_dh(ctx, dh) < 0) {
                    Ns_Log(Error, "nsssl: Couldn't set DH parameters");
                    return TCL_ERROR;
                }
                DH_free(dh);
            }
        }
#endif

    }

#if OPENSSL_VERSION_NUMBER >= 0x10101000L
    SSL_CTX_set_quiet_shutdown(ctx, 1);
#endif

    return TCL_OK;

 fail:
    SSL_CTX_free(ctx);
    *ctxPtr = NULL;

    return TCL_ERROR;
}



/*
 *----------------------------------------------------------------------
 *
 * Ns_TLS_SSLAccept --
 *
 *      Initialize a socket as ssl socket and wait until the socket
 *      is usable (is accepted, handshake performed)
 *
 * Results:
 *      A standard Tcl result.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */

int
Ns_TLS_SSLAccept(Tcl_Interp *interp, NS_SOCKET sock, NS_TLS_SSL_CTX *ctx,
                 NS_TLS_SSL **sslPtr)
{
    NS_TLS_SSL     *ssl;
    int             result = TCL_OK;

    NS_NONNULL_ASSERT(interp != NULL);
    NS_NONNULL_ASSERT(ctx != NULL);
    NS_NONNULL_ASSERT(sslPtr != NULL);

    ERR_clear_error();
    ssl = SSL_new(ctx);
    *sslPtr = ssl;
    if (ssl == NULL) {
        unsigned long errorCode = ERR_get_error();
        char          errorBuffer[256];
        const char   *errMsg = "SSL_new failed (no OpenSSL error queued)";

        if (errorCode != 0u) {
            ERR_error_string_n(errorCode, errorBuffer, sizeof(errorBuffer));
            errMsg = errorBuffer;
        }
        Ns_TclPrintfResult(interp, "SSLAccept failed: %s", errMsg);
        Ns_Log(Debug, "SSLAccept failed: %s", errMsg);
        result = TCL_ERROR;

    } else {
        Ns_Time       deadline;
        Ns_ReturnCode waitStatus = NS_OK;
        int           rc, err, socketError;

        Ns_GetTime(&deadline);
        Ns_IncrTime(&deadline, 60, 0);

        SSL_set_fd(ssl, sock);
        SSL_set_accept_state(ssl);

        for (;;) {
            Ns_Time now, remaining;

            ERR_clear_error();
#ifdef _WIN32
            SetLastError(0);
#else
            errno = 0;
#endif
            rc = SSL_do_handshake(ssl);
            socketError = ns_sockerrno;
            err = SSL_get_error(ssl, rc);

            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                break;
            }

            Ns_GetTime(&now);
            if (Ns_DiffTime(&deadline, &now, &remaining) <= 0) {
                waitStatus = NS_TIMEOUT;
                break;
            }
            waitStatus = Ns_SockTimedWait(sock,
                                         err == SSL_ERROR_WANT_READ ? NS_SOCK_READ : NS_SOCK_WRITE,
                                         &remaining);
            if (waitStatus != NS_OK) {
                break;
            }
        }

        if (!SSL_is_init_finished(ssl)) {
            unsigned long errorCode = ERR_get_error();
            char          errorBuffer[256];
            const char   *errMsg = errorBuffer;

            if (waitStatus == NS_TIMEOUT) {
                errMsg = "TLS handshake timed out";
            } else if (waitStatus != NS_OK) {
                errMsg = "socket wait failed during TLS handshake";
            } else if (errorCode != 0u) {
                ERR_error_string_n(errorCode, errorBuffer, sizeof(errorBuffer));
            } else if (err == SSL_ERROR_ZERO_RETURN) {
                snprintf(errorBuffer, sizeof(errorBuffer),
                         "peer closed TLS connection during handshake (SSL_ERROR_ZERO_RETURN)");
            } else if (err == SSL_ERROR_SYSCALL && socketError != 0) {
                snprintf(errorBuffer, sizeof(errorBuffer),
                         "socket error during TLS handshake: %s (SSL_ERROR_SYSCALL)",
                         ns_sockstrerror(socketError));
            } else if (err == SSL_ERROR_SYSCALL && rc == 0) {
                snprintf(errorBuffer, sizeof(errorBuffer),
                         "peer closed connection during TLS handshake (unexpected EOF)");
            } else {
                snprintf(errorBuffer, sizeof(errorBuffer),
                         "TLS handshake incomplete (SSL_get_error=%d, return=%d; no OpenSSL error queued)",
                         err, rc);
            }
            Ns_TclPrintfResult(interp, "ssl accept failed: %s", errMsg);
            Ns_Log(Debug, "SSLAccept failed: %s", errMsg);

            SSL_free(ssl);
            *sslPtr = NULL;
            result = TCL_ERROR;
        }
    }

    return result;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_SSLRecvBufs2 --
 *
 *      Read data from a nonblocking socket into a vector of buffers.
 *      Ns_SockRecvBufs2() is similar to Ns_SockRecvBufs() with the
 *      following differences:
 *        a) the first argument is an SSL *
 *        b) it performs no timeout handliong
 *        c) it returns the sockstate in its last argument
 *
 * Results:
 *      Number of bytes read or -1 on error.  The return
 *      value will be 0 when the peer has performed an orderly shutdown.
 *      The resulting sockstate has one of the following codes:
 *
 *      NS_SOCK_READ, NS_SOCK_DONE, NS_SOCK_AGAIN, NS_SOCK_EXCEPTION
 *
 * Side effects:
 *      May wait for given timeout if first attempt would block.
 *
 *----------------------------------------------------------------------
 */

ssize_t
Ns_SSLRecvBufs2(SSL *sslPtr, struct iovec *bufs, int UNUSED(nbufs),
                Ns_SockState *sockStatePtr, unsigned long *errnoPtr)
{
    ssize_t       nRead = 0;
    int           got = 0, sock, n, err;
    char         *buf = NULL;
    unsigned long sslERRcode = 0u;
    char          errorBuffer[256];
    Ns_SockState  sockState = NS_SOCK_READ;

    NS_NONNULL_ASSERT(sslPtr != NULL);
    NS_NONNULL_ASSERT(bufs != NULL);
    NS_NONNULL_ASSERT(sockStatePtr != NULL);

    buf = (char *)bufs->iov_base;
    sock = SSL_get_fd(sslPtr);

    ERR_clear_error();
    n = SSL_read(sslPtr, buf + got, (int)bufs->iov_len - got);
    err = SSL_get_error(sslPtr, n);
    //Ns_Log(Notice, "=== SSL_read(%d) received:%d, err:%d", sock, n, err);

    switch (err) {
    case SSL_ERROR_NONE:
        if (n < 0) {
            Ns_Log(Debug, "SSL_read(%d) received:%d, but have not SSL_ERROR", sock, n);
            nRead = n;
        } else {
            got += n;
            Ns_Log(Debug, "SSL_read(%d) got:%d", sock, got);
            nRead = got;
        }
        break;

    case SSL_ERROR_ZERO_RETURN:

        Ns_Log(Debug, "SSL_read(%d) ERROR_ZERO_RETURN got:%d", sock, got);

        nRead = got;
        sockState = NS_SOCK_DONE;
        break;

    case SSL_ERROR_WANT_READ:

        Ns_Log(Debug, "SSL_read(%d) ERROR_WANT_READ got:%d", sock, got);

        nRead = got;
        sockState = NS_SOCK_AGAIN;
        break;

    case SSL_ERROR_SYSCALL:

        sslERRcode = ERR_get_error();
        Ns_Log(Debug, "SSL_read(%d) SSL_ERROR_SYSCALL got:%d sslERRcode %lu: %s", sock, got,
               sslERRcode, ERR_error_string(sslERRcode, errorBuffer));

        if (sslERRcode == 0) {
            Ns_Log(Debug, "SSL_read(%d) ERROR_SYSCALL (eod?), got:%d", sock, got);
            nRead = got;
            sockState = NS_SOCK_DONE;
            break;
        } else {
            const char *ioerr;

            ioerr = ns_sockstrerror(ns_sockerrno);
            Ns_Log(Debug, "SSL_read(%d) ERROR_SYSCALL %s", sock, ioerr);
        }
        NS_FALL_THROUGH; /* fall through */

    default:
        sslERRcode = ERR_get_error();

        Ns_Log(Debug, "SSL_read(%d) error handler err %d sslERRcode %lu",
               sock, err, sslERRcode);
        /*
         * Starting with the commit in OpenSSL 1.1.1 branch
         * OpenSSL_1_1_1-stable below, at least HTTPS client requests
         * answered without an explicit content length start to
         * fail. This can be tested with:
         *
         *      ns_logctl severity Debug(task) on
         *      ns_http run https://www.google.com/
         *
         * The fix below just triggers for exactly this condition to
         * provide a graceful end for these requests.
         *
         * https://github.com/openssl/openssl/commit/db943f43a60d1b5b1277e4b5317e8f288e7a0a3a
         */
        if (err == SSL_ERROR_SSL) {
            int reasonCode = ERR_GET_REASON(sslERRcode);

            Ns_Log(Debug, "SSL_read(%d) error handler SSL_ERROR_SSL sslERRcode %lu reason code %d",
                   sock, sslERRcode, reasonCode);
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
            if (reasonCode == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
                /*
                 * Only complain loudly, when socket not in init
                 * mode. SSL_in_init() returns 1 if the SSL/TLS state
                 * machine is currently processing or awaiting
                 * handshake messages, or 0 otherwise.
                 */
                Ns_LogSeverity level = (SSL_in_init(sslPtr) == 1 ? Debug : Notice);

                Ns_Log(level, "SSL_read(%d) ERROR_SYSCALL sees UNEXPECTED_EOF_WHILE_READING", sock);
                nRead = got;
                sockState = NS_SOCK_DONE;
                break;
            }
#endif
            if (reasonCode == SSL_R_SSLV3_ALERT_CERTIFICATE_UNKNOWN) {
                Ns_Log(Notice, "SSL_read(%d) client complains: CERTIFICATE_UNKNOWN", sock);
                nRead = 0;
                sockState = NS_SOCK_AGAIN;
                break;
            }
            if (reasonCode == SSL_R_UNSUPPORTED_PROTOCOL) {
                struct NS_SOCKADDR_STORAGE sa;
                socklen_t socklen = (socklen_t)sizeof(sa);
                char      ipString[NS_IPADDR_SIZE];

                if ( getpeername(sock, (struct sockaddr *)&sa, &socklen) == 0) {
                    ns_inet_ntop((struct sockaddr *)&sa, ipString, sizeof(ipString));
                } else {
                    ipString[0] = '\0';
                }
                Ns_Log(Notice, "SSL_read(%d) client requested unsupported protocol: %s from peer %s",
                       sock, SSL_get_version(sslPtr), ipString);
            }
        }
        /*
         * Report all sslERRcodes from the OpenSSL error stack as
         * "notices" in the system log file.
         */
        while (sslERRcode != 0u) {
            Ns_Log(Notice, "SSL_read(%d): %s",
                   sock, ERR_error_string(sslERRcode, errorBuffer));
            sslERRcode = ERR_get_error();
        }

        SSL_set_shutdown(sslPtr, SSL_RECEIVED_SHUTDOWN);
        //Ns_Log(Notice, "SSL_read(%d) error after shutdown", sock);
        nRead = -1;
        break;

    }

    if (nRead < 0) {
        sockState = NS_SOCK_EXCEPTION;
        *errnoPtr = sslERRcode;
    }

    *sockStatePtr = sockState;
    Ns_Log(Debug, "### SSL_read(%d) return:%ld sockState:%.2x", sock, nRead, sockState);

    return nRead;
}


/*
 *----------------------------------------------------------------------
 *
 * Ns_SSLSendBufs2 --
 *
 *      Send a vector of buffers on a nonblocking TLS socket.
 *      It is similar to Ns_SockSendBufs() except that it
 *        a) receives an SSL * as first argument
 *        b) it does not care about partial writes,
 *           it simply returns the number of bytes sent.
 *        c) it never blocks
 *        d) it does not try corking
 *
 * Results:
 *      Number of bytes sent (which might be also 0 on NS_EAGAIN cases)
 *      or -1 on error.
 *
 * Side effects:
 *      None.
 *
 *----------------------------------------------------------------------
 */
ssize_t
Ns_SSLSendBufs2(SSL *ssl, const struct iovec *bufs, int nbufs)
{
    ssize_t sent = 0;

    NS_NONNULL_ASSERT(ssl != NULL);
    NS_NONNULL_ASSERT(bufs != NULL);

    if (nbufs > 1) {
        /* sent = -1; to silence bad static checkers (cppcheck), fb infer complains when set */
        Ns_Fatal("Ns_SSLSendBufs2: can handle at most one buffer at the time");

    } else if (bufs[0].iov_len > 0) {
        int  err;

        sent = SSL_write(ssl, bufs[0].iov_base, (int)bufs[0].iov_len);
        err = SSL_get_error(ssl, (int)sent);

        if (err == SSL_ERROR_WANT_WRITE) {
            sent = 0;

        } else if (err == SSL_ERROR_SYSCALL) {
            Ns_Log(Debug, "SSL_write ERROR_SYSCALL %s", ns_sockstrerror(ns_sockerrno));

        } else if (err != SSL_ERROR_NONE) {
            Ns_Log(Debug, "SSL_write: sent:%ld, error:%d", sent, err);
        }
    }

    return sent;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_SSLSetErrorCode --
 *
 *      Set the Tcl error code in the interpreter based on the
 *      provided numeric value (OpenSSL error value) and return the
 *      error message.
 *
 * Results:
 *      Error message in form of a string.
 *
 * Side effects:
 *      Sets Tcl error code.
 *
 *----------------------------------------------------------------------
 */
const char *
Ns_SSLSetErrorCode(Tcl_Interp *interp, unsigned long sslERRcode)
{
    const char *errorMsg;

    NS_NONNULL_ASSERT(interp != NULL);

    if (ERR_GET_LIB(sslERRcode) == ERR_LIB_SYS) {
        errorMsg = Ns_PosixSetErrorCode(interp, ERR_GET_REASON(sslERRcode));
    } else {
        char errorBuf[256];
        /*
         * Get long human readable error message from OpenSSL (including
         * hex error code, library, and reason string).
         */
        ERR_error_string_n(sslERRcode, errorBuf, sizeof(errorBuf));

        Tcl_SetErrorCode(interp, "OPENSSL", errorBuf, (char *)0L);
        errorMsg = ERR_reason_error_string(sslERRcode);
    }

    return errorMsg;
}

/*
 *----------------------------------------------------------------------
 *
 * Ns_SSLErrorString --
 *
 *      Convert an OpenSSL error code into a human-readable error
 *      message.
 *
 *      OpenSSL system errors are converted using their embedded
 *      platform error number. Native OpenSSL errors are formatted
 *      using the OpenSSL error-string interface.
 *
 *      The resulting message is written to the caller-provided buffer.
 *      The buffer size must be greater than zero. The result is
 *      truncated when necessary.
 *
 * Results:
 *      Pointer to buffer.
 *
 * Side effects:
 *      Writes a null-terminated string to buffer.
 *
 *----------------------------------------------------------------------
 */
const char *
Ns_SSLErrorString(unsigned long errorCode,
                  char *buffer, size_t bufferSize)
{
    if (ERR_GET_LIB(errorCode) == ERR_LIB_SYS) {
        snprintf(buffer, bufferSize, "%s",
                 ns_sockstrerror(ERR_GET_REASON(errorCode)));
    } else {
        ERR_error_string_n(errorCode, buffer, bufferSize);
    }

    return buffer;
}


#else

void NsInitOpenSSL(void)
{
    Ns_Log(Notice, "No support for OpenSSL compiled in");
}

/*
 * Dummy stub functions, for the case, when NaviServer is built without
 * OpenSSL support, e.g. when built for the option --without-openssl.
 */

int
Ns_TLS_SSLConnect(Tcl_Interp *interp, NS_SOCKET UNUSED(sock), NS_TLS_SSL_CTX *UNUSED(ctx),
                  const char *UNUSED(sni_hostname), const Ns_Time *UNUSED(timeoutPtr),
                  NS_TLS_SSL **UNUSED(sslPtr))
{
    Ns_TclPrintfResult(interp, "SSLCreate failed: no support for OpenSSL built in");
    return TCL_ERROR;
}

int
Ns_TLS_SSLAccept(Tcl_Interp *interp, NS_SOCKET UNUSED(sock), NS_TLS_SSL_CTX *UNUSED(ctx),
                 NS_TLS_SSL **UNUSED(sslPtr))
{
    Ns_TclPrintfResult(interp, "SSLAccept failed: no support for OpenSSL built in");
    return TCL_ERROR;
}

int
Ns_TLS_CtxClientCreate(Tcl_Interp *interp,
                       const char *UNUSED(cert), const char *UNUSED(caFile), const char *UNUSED(caPath), bool UNUSED(verify),
                       NS_TLS_SSL_CTX **UNUSED(ctxPtr))
{
    Ns_TclPrintfResult(interp, "CtxCreate failed: no support for OpenSSL built in");
    return TCL_ERROR;
}

int
Ns_TLS_CtxServerCreate(Tcl_Interp *interp,
                       const char *UNUSED(cert), const char *UNUSED(caFile), const char *UNUSED(caPath),
                       bool UNUSED(verify), const char *UNUSED(ciphers), const char *UNUSED(ciphersuites),
                       const char *UNUSED(protocols),
                       NS_TLS_SSL_CTX **UNUSED(ctxPtr))
{
    ReportError(interp, "CtxServerCreate failed: no support for OpenSSL built in");
    return TCL_ERROR;
}

void
Ns_TLS_CtxFree(NS_TLS_SSL_CTX *UNUSED(ctx))
{
    /* dummy stub */
}

int
Ns_TLS_CtxServerInit(const char *UNUSED(path), Tcl_Interp *UNUSED(interp),
                     unsigned int UNUSED(flags),
                     void *UNUSED(app_data),
                     NS_TLS_SSL_CTX **UNUSED(ctxPtr))
{
    return TCL_OK;
}

#endif

/*
 * Local Variables:
 * mode: c
 * c-basic-offset: 4
 * fill-column: 70
 * indent-tabs-mode: nil
 * End:
 */
