#pragma once
#include "common.h"

// kaiHEN hands an hbloader-started NRO the same privileged objects that the
// PC version of OunceCake took from the ns2jb RPC session:
//  - a clone of the promoted FS proxy root (fsp-srv with full access)
//  - an SM session with FS's identity, which can open ncm, lr, es, fsp-pr,
//    fsp-ldr and the other services the dumper needs.
Result services_init(void);
void services_exit(void);

// The FS proxy root, converted to a domain.
Service* fs_root(void);

// Opens (and caches) a service by name through HEN's SM, falling back to
// the program's own SM session. Do not close the returned Service.
Result service_get(const char* name, Service** out);

// Opens a new, uncached session. The caller closes it.
Result service_open_fresh(const char* name, Service* out);

// Small typed wrappers over raw commands on the FS root.
Result root_get_program_id(const char* path, u8 attributes, u64* out);
Result root_open_filesystem(const char* path, u8 attributes, u32 fs_type, u64 program_id, FsFileSystem* out);
Result root_open_storage_by_path(const char* path, u8 attributes, u32 proxy_type, FsStorage* out);
Result root_open_filesystem_with_patch(u64 program_id, u32 fs_type, FsFileSystem* out);
Result root_open_data_storage_by_program_id(u64 program_id, FsStorage* out);
Result root_open_data_storage_by_data_id(u64 data_id, u8 storage, FsStorage* out);
Result root_register_program_index_map(const void* entries, u32 count);
