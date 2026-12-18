#---------------------------------------------------------------------
# Server's DB configuration -- core module "nsdb"
#---------------------------------------------------------------------
ns_section ns/server/$server/modules {
    ns_param nsdb    nsdb
}

# Pools available through NaviServer's ns_db API.
ns_section ns/server/$server/db {
    set db_pools {pool1 pool2 pool3}
    if {"nsdbsqlite" in $extramodules} {
        lappend db_pools smtp_sqlite
    }
    if {"nsdblmdb" in $extramodules} {
        lappend db_pools throttle_lmdb
    }
    ns_param pools       [join $db_pools ,]
    ns_param defaultpool pool1
}

if {"nsdblmdb" in $extramodules} {
    ns_section ns/server/$server/xotcl-request-monitor {
        ns_param checkpointpool throttle_lmdb
    }
}

# Pools used by OpenACS's db_* API.
ns_section ns/server/${server}/acs/database {
    ns_param database_names {main}
    ns_param pools_main     {pool1 pool2 pool3}
}
