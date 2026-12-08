// A small JSON reader for GameBanana's API answers (gb_api.c): the whole text parsed once into a flat node table, then
// read by key and index. Strict RFC 8259 (no comments, no trailing commas), at most GB_JSON_DEPTH levels; strings are
// unescaped only when read (gb_json_str), so a 2 MiB listing costs one table of nodes and no copies.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GB_JSON_DEPTH = 64 };
enum { GB_JNULL, GB_JBOOL, GB_JNUM, GB_JSTR, GB_JARR, GB_JOBJ };

typedef struct {
    uint8_t type;
    uint8_t truth;          // GB_JBOOL
    uint32_t start, len;    // the value's text (a string's without its quotes)
    int32_t first, next;    // first child, next sibling (-1 none); an object's children are its keys, a key's first
                            // child its value
    uint32_t count;         // children of an array or object
} GbJsonNode;

typedef struct {
    const char *text;
    size_t size;
    GbJsonNode *nodes;
    uint32_t n, cap;
} GbJson;

// Parses text[0..size). 1 on success (j filled; free with gb_json_free), 0 on any syntax error, too deep a nesting,
// or more than max_nodes values (0: size / 2 + 16, which no valid text exceeds).
int gb_json_parse(GbJson *j, const char *text, size_t size, uint32_t max_nodes);
void gb_json_free(GbJson *j);

// The member key of object node obj (-1 when obj is not an object or has no such key); the i-th element of an array.
int gb_json_get(const GbJson *j, int obj, const char *key);
int gb_json_at(const GbJson *j, int arr, uint32_t i);
int gb_json_type(const GbJson *j, int node);   // -1 for a missing node
// A path of keys from node: gb_json_path(j, 0, "_aSubmitter", "_sName", NULL).
int gb_json_path(const GbJson *j, int node, ...);

// A string node unescaped into out as UTF-8 (cut at a character boundary, always NUL-terminated); a number or bool
// node gives its text. Returns the bytes written, 0 for a missing or null node.
size_t gb_json_str(const GbJson *j, int node, char *out, size_t cap);
// A number (or a string holding one) as an integer, def when missing or not a number.
int64_t gb_json_int(const GbJson *j, int node, int64_t def);
int gb_json_bool(const GbJson *j, int node, int def);

#ifdef __cplusplus
}
#endif
