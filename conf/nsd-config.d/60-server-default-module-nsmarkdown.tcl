#---------------------------------------------------------------------
# Server-side Markdown support -- optional module "nsmarkdown"
#---------------------------------------------------------------------
# README.md and NEWS.md are installed in pages/doc unconditionally.
# Fastpath serves the originals as text/markdown when nsmarkdown is absent.
set markdownFile [file join [ns_info bindir] nsmarkdown.so]
if {[file isfile $markdownFile] && [file readable $markdownFile]} {
    ns_section ns/server/default/modules {
        ns_param nsmarkdown $markdownFile
    }
}

# Register only Markdown URLs: existing HTML manuals and assets use fastpath.
ns_section ns/server/default/tcl {
    ns_param initcmds {
        set markdownDocRoot [file join [ns_server pagedir] doc]
        if {[info commands ns_register_markdown_docs] ne "" && [file isdirectory $markdownDocRoot]} {
            ns_register_markdown_docs $markdownDocRoot /doc
        }
    }
}
