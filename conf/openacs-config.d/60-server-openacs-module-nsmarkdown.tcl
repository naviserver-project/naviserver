#---------------------------------------------------------------------
# Server-side Markdown support -- optional module "nsmarkdown"
#---------------------------------------------------------------------
# Load automatically when installed, as in nsd-config. No servermodules
# setting is required. OpenACS retains its own documentation URL handling.
set markdownFile [file join [ns_info bindir] nsmarkdown.so]
if {[file isfile $markdownFile] && [file readable $markdownFile]} {
    ns_section ns/server/$server/modules {
        ns_param nsmarkdown $markdownFile
    }
}
