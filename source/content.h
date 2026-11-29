#pragma once
#include "common.h"

// Content meta types.
#define META_APPLICATION 0x80
#define META_PATCH 0x81
#define META_ADDON 0x82
#define META_DATAPATCH 0x84

// Content types inside a package.
enum { CT_META = 0, CT_PROGRAM = 1, CT_DATA = 2, CT_CONTROL = 3, CT_HTML = 4, CT_LEGAL = 5, CT_DELTA = 6 };

typedef struct {
    u8 id[16];
    u8 attributes;
    u8 type;
    u8 program_index;
} ContentRef;

// One installed package (application, update, DLC or DLC update) on one storage.
typedef struct {
    u64 title;          // the package's own ID
    u32 version;
    u8 storage;
    u8 key[16];         // NcmContentMetaKey
    ContentRef* contents;
    u32 content_count;
    u64 data_title;       // META_DATAPATCH: the DLC it patches
    u64 data_patch_title; // META_ADDON: its DLC update, if any
} Record;

typedef struct {
    Record* v;
    size_t n, cap;
} Records;

void records_free(Records* r);

typedef enum { SEL_BASE, SEL_UPDATE, SEL_DLC, SEL_DATAPATCH } Selection;

// A content that ncm resolved to a path, ready to mount.
typedef struct Source {
    u8 storage;
    char path[CONTENT_PATH_BYTES];
    u8 attributes;
    u8 content_type;
    u8 content_id[16];
    u8 program_index;
    u32 version;
    u8 meta_type;
    u8 meta_key[16];
    u64 application_title;
    u64 content_title;
    u64 runtime_program_id;
    bool has_runtime_program_id;
    Selection selection;
    u64 data_title;
    u64 data_patch_title;
    struct Source* original; // the matching base content, when there is one
} Source;

// Lists installed packages of meta_type that belong to app_title (or every
// application when app_title is 0 and meta_type is META_APPLICATION).
Result discover_installed(u64 app_title, u8 meta_type, bool load_contents, Records* out);

// Resolves one content of a package. rec may be NULL for "latest
// installed application", in which case content_type picks the content.
Result resolve_content(u64 app_title, u8 storage, Selection kind, const Record* rec,
                       const ContentRef* content, u8 content_type, Source* out);

// Finds the installed base Program content on any storage.
Result find_original_content(u64 app_title, Source* out);

typedef struct {
    u64 title;
    char name[0x201];
    u8 storages[3];
    u32 storage_count;
} Game;

Result discover_games(Game** out, size_t* count);
const char* storage_name(u8 storage);
