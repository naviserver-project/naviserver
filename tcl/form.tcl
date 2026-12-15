#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# The Initial Developer of the Original Code and related documentation
# is America Online, Inc. Portions created by AOL are Copyright (C) 1999
# America Online, Inc. All Rights Reserved.
#
#

#
# form.tcl -- Handle url-encoded or multi-part forms.
#
# Multi-part forms are described in RFC 1867:
#
#   http://www.ietf.org/rfc/rfc1867.txt
#
# Briefly, use:
#
#   <form enctype="multipart/form-data" action="url" method=post>
#   First file: <input name="file1" type="file">
#   Second file: <input name="file2" type="file">
#   <input type="submit">
#   </form>
#
# and then access with:
#
#   set tmpfile1 [ns_getformfile file1]
#   set tmpfile2 [ns_getformfile file2]
#   set fp1 [open $tmpfile1]
#   set fp2 [open $tmpfile2]
#
# Temp files created by ns_getform are removed when the connection closes.
#


#
# ns_queryget --
#
#   Get a value from the http form.
#
# Results:
#   Value for the given key or empty if no form found.
#
# Side effects:
#   May cache current form.
#

proc ns_queryget {key {value ""}}  {

    set form [ns_getform]

    if {$form ne {}} {
        set tmp [ns_set iget $form $key]
        if {[string length $tmp]} {
            set value $tmp
        }
    }

    return $value
}


#
# ns_querygetall --
#
#   Get all values of the same key name from the http form.
#
# Results:
#   Values of the key or default if no value found.
#
# Side effects:
#   May cache current form.
#

proc ns_querygetall {key {default ""}} {

    set form [ns_getform]

    if {$form eq {}} {
        set result $default
    } else {
        set result {}
        set size [ns_set size $form]
        set lkey [string tolower $key]

        #
        # Loop over all keys in the formdata, find all that
        # case-insensitively match the passed-in key and
        # append the values to the return list.
        #

        for {set i 0} {$i < $size} {incr i} {
            set k [ns_set key $form $i]
            if {[string tolower $k] == $lkey} {
                if {[string length [ns_set value $form $i]]} {
                    lappend result [ns_set value $form $i]
                }
            }
        }
        if {$result eq ""} {
            set result $default
        }
    }

    return $result
}


#
# ns_queryexists --
#
#   Check if a form key exists.
#
# Results:
#   True of the key exists or false if not.
#
# Side effects:
#   May cache current form.
#

proc ns_queryexists {key} {

    set form [ns_getform]
    set i -1

    if {$form ne {}} {
        set i [ns_set ifind $form $key]
    }

    return [expr {$i >= 0}]
}


#
# ns_getform --
#
#   Return the connection form, copying multipart form data
#   into temp files if necessary.
#
# Results:
#   A set with form key/value pairs or empty if no form found
#
# Side effects:
#   May create number of temporary files for multipart-form-data
#   forms containing data from uploaded files. Also registers
#   an [ns_atclose] callback to delete those file on conn close.
#

proc ns_getform {args}  {
    ns_parseargs {
        {-fallbackcharset ""}
        {charset ""}
    } $args

    if {![ns_conn isconnected]} {
        return
    }

    #
    # If a charset has been specified, use ns_urlcharset
    # to alter the current conn's urlcharset.
    # This can cause cached formsets to get flushed.
    #

    if {$charset ne {}} {
        ns_urlcharset $charset
    }

    #
    # This depends on the fact that global variables
    # in the interpreter are cleaned up on connection
    # close by the [ns_cleanup] command.
    #
    # Also, form caching over the global Tcl variable
    # is not needed any as all is done on C-level.
    #

    if {![info exists ::_ns_form]} {
        try {
            set ::_ns_form [ns_conn form -fallbackcharset $fallbackcharset]
        } on error {errorMsg errorDict} {
            #
            # Opt-in probe reporting replaces the regular diagnostic for the
            # recognized scanner suffix. Other encoding errors are unchanged.
            # The flag is cleared by ns_cleanupvars between requests.
            # Only server-defined text and the peer address enter the marker.
            #
            if {[ns_config -bool "ns/server/[ns_info server]" logfail2banprobes false]
                && [dict get $errorDict -errorcode] eq "NS_INVALID_UTF8"
                && [string match -nocase {*%c0%a7%c0%a2%252527%252522%5c'%5c"*} $errorMsg]} {
                if {![info exists ::_ns_form_probe_logged]} {
                    set ::_ns_form_probe_logged 1
                    ns_log Notice "F2B_NAVISERVER_PROBE ip=[ns_conn peeraddr] reason=invalid-utf8-injection"
                }
            } else {
                ns_log warning "'ns_conn form' raised error: $errorMsg\n[ns_set format [ns_conn headers]]"
            }
            return -options $errorDict $errorMsg
        }
        #set ::_ns_form [ns_conn form -fallbackcharset $fallbackcharset]

        foreach name [ns_set keys $::_ns_form] {
            if {[string match "*.tmpfile" $name]} {
                ns_log warning "Someone tries to sneak-in a fake upload file " \
                    "'$name' value '[ns_set get $::_ns_form $name]': [ns_conn url]"
                ns_set delkey $::_ns_form $name
            }
        }

        set tmpfile [ns_conn contentfile]
        if { $tmpfile eq "" } {
            #
            # Get the content via memory (indirectly via [ns_conn
            # content], the command [ns_conn form] does this)
            #
            ns_log debug "ns_getform: get content from memory (files [ns_conn files])"
            foreach {file} [ns_conn files] {
                set offs [ns_conn fileoffset $file]
                set lens [ns_conn filelength $file]
                set hdrs [ns_conn fileheaders $file]
                foreach off $offs len $lens hdr $hdrs {

                    set fp [ns_opentmpfile tmpfile]
                    #set nocomplain [expr {$::tcl_version < 9.0 ? "" : "-profile tcl8"}]
                    set nocomplain "" ;# Tcl9 is a moving target, not sure yet, how this will end up when released
                    try {
                        fconfigure $fp {*}$nocomplain -translation binary
                    } on error {errorMsg} {
                        ns_log warning "ns_getform: fconfigure of temporary file returned: $errorMsg"
                    }

                    ns_atclose [list file delete -- $tmpfile]
                    ns_conn copy $off $len $fp
                    close $fp

                    lappend ::_ns_formfiles($file) $tmpfile
                    set type [ns_set get $hdr content-type]
                    ns_set put $::_ns_form $file.content-type $type
                    # NB: Insecure, access via ns_getformfile.
                    ns_set put $::_ns_form $file.tmpfile $tmpfile
                }
            }
        } else {
            #
            # Get the content via external spool file
            #
            ns_log debug "ns_getform: get content from file"
            try {
                #
                # We have to provide a fallback charset here,
                # otherwise, ns_parseformfile would fail, and we
                # would not be able to query the "_charset_" field.
                #
                if {$fallbackcharset eq ""} {
                    set fallbackcharset iso8859-1
                }
                ns_parseformfile \
                    -fallbackcharset $fallbackcharset \
                    $tmpfile \
                    $::_ns_form \
                    [ns_conn contenttype]
            } on error {errorMsg errorDict} {
                #ns_log notice "ns_parseformfile: error in first round, set = [ns_set array $::_ns_form]"
            } on ok {result} {
                set errorDict ""
            }
            set defaultCharset [ns_set get $::_ns_form "_charset_" ""]
            #ns_log notice "ns_parseformfile: call OK -> _charset_ '$defaultCharset'"

            if {$defaultCharset ne ""}  {
                ns_set truncate $::_ns_form 0
                #ns_log notice "ns_parseformfile: second round with charset <$defaultCharset>"
                ns_parseformfile \
                    -encoding [ns_encodingforcharset $defaultCharset] \
                    -fallbackcharset $fallbackcharset \
                    $tmpfile \
                    $::_ns_form \
                    [ns_conn contenttype]
            } elseif {$errorDict ne ""} {
                #
                # There was no "_charset_" specified, throw the error
                # caught above.
                #
                throw [dict get $errorDict -errorcode] $errorMsg
            }
            ns_atclose [list file delete -- $tmpfile]
        }
    }

    return $::_ns_form
}


#
# ns_getformfile --
#
#   Return a tempfile for a form file field.
#
# Result:
#   Path of the temporary file or empty if no file found.  When the
#   INPUT element of the file contains the HTML5 attribute "multiple",
#   a list of filenames is potentially returned.
#
# Side effects:
#   None.
#

if {$::tcl_version < 8.6} {
    #
    # A version before lmap
    #
    proc ns_getformfile {name} {
        set result {}
        set form [ns_getform]
        if {[ns_set find $form $name.tmpfile] > -1} {
            foreach {k v} [ns_set array $form] {
                if {$k ne "$name.tmpfile"} continue
                lappend result $v
            }
        }
        return $result
    }
} else {
    #
    # More modern version
    #
    proc ns_getformfile {name} {
        set form [ns_getform]
        if {[ns_set find $form $name.tmpfile] > -1} {
            return [lmap {k v} [ns_set array $form] {
                if {$k ne "$name.tmpfile"} continue
                set v
            }]
        }
    }
}

#
# ns_openexcl --
#
#   Open a file with exclusive rights. This call will fail if
#   the file already exists in which case "" is returned.
#
# Results:
#   Path of the temporary file or empty if unable to create one.
#
# Side effects:
#   Will attempt unlimited number of times to create new file.
#   This might potentially last long time.
#

proc ns_openexcl {file} {

    if {[catch {set fp [open $file {RDWR CREAT EXCL}]} err]} {
        if {[lindex $::errorCode 1] ne "EEXIST"} {
            return -code error $err
        }
        return
    }

    return $fp
}

if {$::tcl_version < 8.6} {
    #
    # For users of Tcl 8.5, the following should be sufficiently
    # equivalent.
    #
    proc ns_opentmpfile {varFilename {template ""}} {
        upvar $varFilename tmpFileName
        set tmpFileName [ns_mktemp -nocomplain {*}$template]
        set fp [ns_openexcl $tmpFileName]
    }
} else {
    proc ns_opentmpfile {varFilename {template ""}} {
        upvar $varFilename tmpFileName
        if {$template eq ""} {
            set template [ns_config ns/parameters tmpdir]/nsd-XXXXXX
        }
        #
        # Apparently, "file tempfile" on windows does not support the
        # path from the template and uses its own understanding, where
        # tempfiles should be placed.
        #
        if {$::tcl_platform(platform) eq "windows"} {
            set tmpFileName [ns_mktemp -nocomplain $template]
            return [open $tmpFileName {RDWR CREAT EXCL}]
        } else {
            return [::file tempfile tmpFileName {*}$template]
        }
    }
}

#
# ns_parseformfile --
#
#    Parse HTTP request body data from a spool file and populate the
#    provided ns_set with the extracted form fields.
#
#    This procedure mirrors the server's internal request-content
#    handling for connections where the request body has been written
#    to a temporary file (spooled content).  It is primarily used by
#    ns_getform when the connection content is not available in
#    memory.
#
# Supported content types:
#
#  * application/x-www-form-urlencoded
#    The complete file is read into memory and decoded as
#    URL-encoded form data.
#
#  * multipart/form-data
#    Individual parts are parsed.  Regular fields are added
#    to the ns_set as name/value pairs.  Uploaded files are
#    written to separate temporary files; their original
#    filename is stored under the field name, and the path to
#    the created temporary file is stored as "name.tmpfile".
#
#  * application/json and structured "+json" types
#    The JSON body is read into memory, parsed via ns_json,
#    and flattened into name/value pairs compatible with the
#    ns_set representation used for form data.
#
# Result:
#    On success, the provided ns_set is populated with parsed
#    name/value pairs.  For multipart uploads, additional entries
#    of the form "name.tmpfile" are created to reference the
#    generated temporary files.
#
# Side effects:
#    May create temporary files for uploaded multipart content.
#    May throw errors on invalid encoding or malformed multipart
#    data.
#


proc ns_parseformfile {args} {
    ns_parseargs {
        {-fallbackcharset ""}
        {-encoding ""}
        file
        form
        ctDict
    } $args

    if { [catch { set fp [open $file r] } errmsg] } {
        ns_log warning "ns_parseformfile could not open $file for reading"
    }
    #file copy -force $file /tmp/upload.raw

    set ctRaw [dict get $ctDict raw]
    set ctType [dict get $ctDict type]
    set ctCharset ""
    set ctBoundary ""
    set ctSuffix ""

    if {[dict exists $ctDict charset]}  { set ctCharset  [dict get $ctDict charset] }
    if {[dict exists $ctDict boundary]} { set ctBoundary [dict get $ctDict boundary] }
    if {[dict exists $ctDict suffix]}   { set ctSuffix   [dict get $ctDict suffix] }

    set jsonCt [expr {$ctType eq "application/json"
                      || $ctType eq "text/json"
                      || ($ctSuffix ne "" && [string equal -nocase $ctSuffix "json"])}]
    #
    # Decide encoding unless we have explicit -encoding from the caller.
    #
    if {$encoding eq ""} {
        if {$jsonCt} {
            #
            # JSON: default is UTF-8 unless charset parameter is provided.
            #
            set default_encoding utf-8
        } else {
            set default_encoding [ns_conn urlencoding]
        }
        set encoding $default_encoding
        if {$ctCharset ne ""} {
            set enc [ns_encodingforcharset $ctCharset]
            if {$enc ne ""} {set encoding $enc}
        }
    }

    if {$jsonCt} {
        #
        # Handle JSON content (spooled): read into memory and parse.
        #
        try {
            fconfigure $fp -translation binary
            set bytes [read $fp]

            if {$encoding ne ""} {
                set json [encoding convertfrom $encoding $bytes]
            } else {
                set json $bytes
            }

            #
            # Flatten JSON to an ns_set (like ns_conn form does in-memory).
            # Copy into provided form set to preserve ns_parseformfile contract.
            #
            set s [ns_json parse -output set $json]
            foreach {name value} [ns_set array $s] {
                if {[string match "*.tmpfile" $name]} {
                    ns_log warning "Someone tries to sneak-in a fake upload file " \
                        "'$name' value '$value': [ns_conn url]"
                } else {
                    ns_set put $form $name $value
                }
            }

            #
            # Cache JSON content for faster access in ns_getjson
            #
            unset -nocomplain ::_ns_json_triples
            ns_log debug "ns_parseformfile: setting cache value:_ns_json_body"
            set ::_ns_json_body $json

        } finally {
            close $fp
        }
        return
    }

    #
    # Handle content type application/x-www-form-urlencoded
    #
    if {[string match "*www-form-urlencoded" $ctType]} {
        try {
            set content [read $fp]
            #ns_log warning "===== ns_parseformfile reads $file $form $contentType -> [string length $content] bytes"
            set s [ns_parsequery -charset $encoding -fallbackcharset $fallbackcharset $content]
            foreach {name value} [ns_set array $s] {
                if {[string match "*.tmpfile" $name]} {
                    ns_log warning "Someone tries to sneak-in a fake upload file " \
                        "'$name' value '$value': [ns_conn url]"
                } else {
                    ns_set put $form $name $value
                }
            }
        } finally {
            close $fp
        }
        return
    }

    #
    # multipart/form-data requires boundary
    #
    if {$ctBoundary eq ""} {
        #ns_log warning "ns_parseformfile skips form processing: content-type '$contentType' options '$options'"
        close $fp
        return
    }

    #
    # Everything below is just for content-type "multipart/form-data"
    #
    ### BEGIN DB
    #set content [read $fp]
    #seek $fp 0
    #ns_log notice "END_OF_CONTENT\n[string range $content end-200 end]"
    #ns_log notice "CONTENT\n$content"
    ### END DB

    fconfigure $fp -translation binary
    set boundary "--$ctBoundary"

    #ns_log notice "PARSE multipart inputfile $fp [fconfigure $fp -encoding]"

    while { ![eof $fp] } {
        #
        # Parse part of a multipart entry, containing a boundary line,
        # a header and the body.
        #
        set raw [gets $fp]
        #ns_log notice "PARSE multipart raw boundary <$raw> match [string match $boundary* [string trim $raw]]"
        if { ![string match $boundary* [string trim $raw]] } {
            continue
        }

        set header_set [ns_set create part_header]

        while { ![eof $fp] } {
            set raw [gets $fp]
            #ns_log notice "PARSE multipart raw header <$raw>"
            if {![ns_valid_utf8 $raw]} {
                ns_log warning "multipart header contains invalid UTF-8: $raw"
                close $fp
                throw NS_INVALID_UTF8 "multipart header contains invalid UTF-8"
            }
            set line [string trimright [encoding convertfrom utf-8 $raw] "\r\n"]
            #ns_log notice "PARSE multipart <$line> after trim"

            if { $line eq "" } {
                #
                # Part header finished
                #
                #ns_log notice "PARSE multipart break [eof $fp]"
                break
            }
            #
            # Parse header line (or header continuation line)
            #
            ns_parseheader $header_set $line
        }
        if {[eof $fp]} {
            break
        }

        #
        # Check, if everything necessary was included in the header.
        #
        set content_disposition [ns_set iget $header_set "content-disposition"]
        if {$content_disposition ne ""} {
            #
            # Parse the content of the disposition header into a dict and
            # get field name and filename.
            #
            set disp [lindex [ns_parsefieldvalue $content_disposition] 0]
            set filename [expr {[dict exist $disp filename] ? [dict get $disp filename] : ""}]
            set name     [expr {[dict exist $disp name] ? [dict get $disp name] : ""}]
            #ns_log notice "PARSE multipart extracted filename <$filename> name <$name>"
        } else {
            set name ""
            set filename ""
            ns_log warning "PARSE multipart no content_disposition"
            continue
        }

        set content_type [ns_set iget $header_set "content-type"]
        if {$content_type ne ""} {
            ns_set put $form $name.content-type $content_type
        }

        ns_set free $header_set

        #
        # In case, we got a filename, there will be an upload file,
        # otherwise it will be an ordinary field, where the value is
        # simply put into the ns_set.
        #
        if { $filename ne "" } {
            #
            # Uploaded file -- save the original filename as the value
            #
            ns_set put $form $name $filename

            #ns_fileskipbom -keepencoding true $fp

            #
            # Get file range for the target file (start ... end).
            #
            set start [tell $fp]
            set end $start

            #
            # Read lines of data until another boundary is found.
            #
            if {1} {
                seek $fp $start
                set t1 [time {
                    set seekChar [ns_fseekchars $fp \n$boundary]
                    #ns_log notice "===== start $start fseekchars $seekChar diff [expr {$seekChar-$start}] blen [string length $boundary]"
                    if {$seekChar == -1} {
                        error "boundary not found"
                    }
                    # move beyond the leading newline
                    incr seekChar
                    set end    $seekChar
                    set length [expr {$end - $start - 2}]
                }]
                #ns_log notice "================== ns_fseekchars start $start end $end length $length // $t1"
            }

            if {0} {
                seek $fp $start
                set end $start
                set t0 [time {
                    while { ![eof $fp] } {
                        #ns_log notice "..... gets from [tell $fp]"
                        set l [gets $fp]
                        #ns_log notice ".... returns <[string range $l 0 10]>"
                        if { [string match $boundary* [string trim $l]] } {
                            #ns_log notice "=================================== GOT boundary <$boundary>"
                            break
                        }
                        set end [tell $fp]
                        #ns_log notice "===== start $start fseekchar [ns_fseekchar $fp \n] end $end"
                    }
                    set length [expr {$end - $start - 2}]
                }]
                #ns_log notice "================== old           start $start end $end length $length // $t0"
            }

            # Create a temp file for the content, which will be
            # deleted when the connection closes.
            #
            # Note that so far the output is written always in
            # binary, no matter what the embedded file-type is.

            set tmp [ns_opentmpfile tmpfile]
            catch {fconfigure $tmp -translation binary}

            if { $length > 0 } {
                seek $fp $start
                #ns_log notice "PARSE multipart fcopy $fp [fconfigure $fp -encoding]" \
                    "-> $tmp [fconfigure $tmp -encoding]"

                #ns_log notice fcopy $fp $tmp -size $length
                fcopy $fp $tmp -size $length
            }

            close $tmp
            seek $fp $end
            ns_set put $form $name.tmpfile $tmpfile

            if { [ns_conn isconnected] } {
                ns_atclose [list file delete -- $tmpfile]
            }

        } else {
            #
            # Ordinary field - read lines until next boundary
            #
            set first 1
            set value ""
            set start [tell $fp]

            while { [gets $fp line] >= 0 } {
                set line [string trimright $line \r]
                if { [string match $boundary* $line] } {
                    break
                }
                if { $first } {
                    set first 0
                } else {
                    append value \n
                }
                append value $line
                set start [tell $fp]
            }
            #ns_log notice "PARSE multipart GOT value <$value>"
            seek $fp $start

            #
            # For ordinary values, newer HTTP specs mandate that
            # the content_type must be omitted, but this was not
            # always so.
            #
            if {$content_type eq "" || [string match "text/*" $content_type]} {
                if {$encoding eq "utf-8" && ![ns_valid_utf8 $value errorString]} {
                    ns_log warning "multipart value for $name contains invalid UTF-8: '$errorString' // $encoding"
                    close $fp
                    throw NS_INVALID_UTF8 "multipart value for $name contains invalid UTF-8"
                }
                set value [encoding convertfrom $encoding $value]
            }
            if {[string match "*.tmpfile" $name]} {
                ns_log warning "Someone tries to sneak-in a fake upload file "\
                    "'$name' value '$value': [ns_conn url]"
            } else {
                ns_set put $form $name $value
            }
        }
    }
    close $fp
}

#
# ns_getcontent --
#
#   Return the content of a request as file or as string, no matter,
#   whether it was spooled during upload into a file or not. The user
#   can specify, whether the result should treated as binary or not.
#   The default is "-as_file true", since this will not run into
#   memory problems on huge files.
#
# Result:
#   Returns the content the filename of the temporary file (default) or the
#   content of the file (when as_file is false).
#

proc ns_getcontent {args} {
    ns_parseargs {
        {-as_file true}
        {-binary true}
    } $args

    if {![string is boolean -strict $as_file]} {
        return -code error "value of '$as_file' is not boolean"
    }
    if {![string is boolean -strict $binary]} {
        return -code error "value of '$binary' is not boolean"
    }

    set contentfile [ns_conn contentfile]
    if {$as_file} {
        #
        # Return the result as a file
        #
        if {$contentfile eq ""} {
            #
            # There is no content file, we have to create it and write
            # the content from [ns_conn content] into it.
            #
            set F [ns_opentmpfile contentfile]
            if {$binary} {
                fconfigure $F -translation binary
                puts -nonewline $F [ns_conn content -binary]
            } else {
                puts -nonewline $F [ns_conn content]
            }
            close $F
        } else {
            #
            # We have already a content file
            #
            if {!$binary} {
                #
                # We have binary content but want text to be readable,
                # so we have to recode. We use here as well utf-8
                # (like in ns_parseformfile), maybe this has to be
                # parameterized in the future.
                #
                set F [open $contentfile r]
                set N [ns_opentmpfile ncontentfile]
                fconfigure $F -translation binary
                fconfigure $N -encoding utf-8
                while {1} {
                    set c [read $F 64000]
                    puts -nonewline $N $c
                    if {[eof $F]} break
                }
                close $F
                close $N
                #
                # We cannot delete the old contentfile, since maybe
                # some other part of the code might require it as well
                # via [ns_conn contentfile]
                #
                set contentfile $ncontentfile
            }
        }
        set result $contentfile
    } else {
        #
        # Return the result as a string. Note that in cases, where the
        # file is huge, this might bloat the memory or crash (running
        # in the current max 2 GB limit on Tcl).
        #
        if {$contentfile eq ""} {
            if {$binary} {
                set result [ns_conn content -binary]
            } else {
                set result [ns_conn content]
            }
        } else {
            set F [open $contentfile r]
            if {$binary} {
                fconfigure $F -translation binary
            }
            set result [read $F]
            close $F
        }
    }
    return $result
}

#
# Request-local cache variables used by ns_getjson:
#
#   ::_ns_json_body
#       Raw JSON request body as string, obtained via ns_getcontent.
#
#   ::_ns_json_triples
#       Canonical JSON triples, obtained via ns_json parse -output triples.
#
#----------------------------------------------------------------------
#
# ns_getjson --
#
#      Return the request JSON body, or its parsed triples form.
#
# Results:
#
#      With default output mode ("json"), return the raw request body as
#      a string. With "-output triples", return the parsed triples form.
#
# Side effects:
#
#      Uses ns_getcontent to retrieve the request body when not cached
#      already. Caches the raw request body in ::_ns_json_body and the
#      parsed triples in ::_ns_json_triples.
#
#----------------------------------------------------------------------
#
proc ns_getjson {args} {
    ns_parseargs {
        {-output json}
    } $args

    # Make sure, we autoparse the content
    ns_getform

    switch -- $output {
        json {
            if {[info exists ::_ns_json_body]} {
                return $::_ns_json_body
            }
            unset -nocomplain ::_ns_json_triples
            return ""
        }
        triples {
            if {[info exists ::_ns_json_triples]} {
                return $::_ns_json_triples
            }
            if {![info exists ::_ns_json_body]} {
                return ""
            }
            set ::_ns_json_triples [ns_json parse -output triples -- $::_ns_json_body]
            return $::_ns_json_triples
        }
        default {
            error "invalid value \"$output\" for -output: should be json or triples"
        }
    }
}

if {[dict get [ns_info buildinfo] with_deprecated]} {
    #
    # ns_resetcachedform --
    #
    #   Reset the http form set currently cached (if any),
    #   optionally to be replaced by the given form set.
    #
    # Results:
    #   None.
    #
    # Side effects:
    #   This procedure is deprecated as connection forms
    #   are already cached on the C-level
    #

    proc ns_resetcachedform {{newform ""}} {
        ns_deprecated "" "Forms are cached on the C level."

        if {[info exists ::_ns_form]} {
            unset ::_ns_form
        }
        if {$newform ne {}} {
            set ::_ns_form $newform
        }
    }

    #
    # ns_isformcached --
    #
    #   Predicate function to answer whether there is
    #   a http form set currently cached.
    #
    # Result:
    #   True of form is already cached, false otherwise.
    #
    # Side effects:
    #   This procedure is deprecated as connection forms
    #   are already cached on the C-level
    #

    proc ns_isformcached {} {
        ns_deprecated "" "Forms are cached on the C level."

        return [info exists ::_ns_form]
    }
}

# Local variables:
#    mode: tcl
#    tcl-indent-level: 4
#    indent-tabs-mode: nil
# End:
