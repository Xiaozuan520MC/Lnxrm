/*
 * Copyright 2026 Xiaozuan520MC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* ld.so -- this system's dynamic linker.  The kernel maps a PT_INTERP image
 * beside the program and jumps here; this file reads the program's PT_DYNAMIC,
 * maps every DT_NEEDED object at a chosen base, applies relocations eagerly
 * and returns the entry for entry.S.  It has no PT_DYNAMIC of its own, so no
 * self-relocation is needed, and must not link libulib.so. */
#include "ulib.h"
#include <types.h> /* PAGE_SIZE and the alignment macros: the same values
                    * the kernel maps with, so a segment cannot be placed
                    * one way here and rounded another way there. */
#include <elf.h>
#include <uapi/lnxrm_tls.h>
#include <uapi/lnxrm_dl.h>

/* The program plus its DT_NEEDED closure.  These are hard stops rather
 * than overruns, and they are deliberately larger than the current tree
 * (one program -> libs4 -> libulib) so a deeper chain fails by name. */
#define MAX_OBJS 32
#define MAX_NEEDED 8
#define PATH_MAX 96

/* One dlopen handle per object slot.  The slot can be reused after an
 * unload, so the generation must match or a stale handle is rejected. */
#define DL_HANDLE_MAGIC 0x4c4e5844u /* "LNXD" */
struct dl_handle {
    u32 magic;
    u32 gen;
    void *obj;
};

/* setjmp/longjmp used only to unwind a failed dlopen (see dljmp.S).  The
 * attribute matters: without it the compiler may assume the call returns
 * once and keep state that the second return would invalidate. */
struct dl_jmp {
    u64 rsp, rbp, rbx, r12, r13, r14, r15, rip;
};
__attribute__((returns_twice)) int dl_setjmp(struct dl_jmp *j);
__attribute__((noreturn)) void dl_longjmp(struct dl_jmp *j);

/* Where unqualified sonames are found.  There is no search path and no
 * LD_LIBRARY_PATH: a DT_NEEDED name resolves here or fails. */
#define LIB_DIR "/lib/"

struct object {
    char path[PATH_MAX];
    u64 base; /* load bias: link address 0 lands here, so every address
               * in the object is base + its link address */
    const Elf64_Dyn *dyn;
    const Elf64_Sym *syms;
    const char *strtab;
    u64 strsz; /* DT_STRSZ: bounds for every st_name / DT_NEEDED offset */
    u64 nsyms; /* SYSV DT_HASH nchain, or the GNU-hash chain walk */
    const Elf64_Rela *rela;
    u64 nrela;
    const Elf64_Rela *plt;
    u64 nplt;
    const Elf64_GnuHash *gnu; /* DT_GNU_HASH, 0 when absent */
    const u16 *versym;        /* .gnu.version array, 0 when absent */
    const Elf64_Verdef *verdef;
    u64 nverdef;
    const Elf64_Verneed *verneed;
    u64 nverneed;
    u64 tls_vaddr; /* PT_TLS template, in link addresses */
    u64 tls_filesz;
    u64 tls_memsz;
    u64 tls_align;
    u64 tls_id;      /* 1-based TCB table index; 0 when there is no TLS */
    i64 tls_off;     /* block start, offset from the TLS area base */
    i64 tls_tp_base; /* tls_off - total: the block's TP-relative base */
    bool used;       /* the slot currently names a loaded object */
    u32 gen;         /* bumped on every load into this slot */
    struct dl_handle handle;
    u32 refcnt;
    bool permanent;  /* startup object: dlclose never unmaps it */
    bool nodelete;   /* RTLD_NODELETE */
    bool global;     /* visible to lookup() from every scope */
    bool inited;
    struct object *group; /* the dlopen root whose closure this object
                           * belongs to; the program for startup objects */
    char soname[PATH_MAX];
    char rpath[PATH_MAX];       /* DT_RPATH of this object */
    char runpath[PATH_MAX];     /* DT_RUNPATH of this object */
    char rpath_chain[PATH_MAX]; /* ancestors' RPATH, nearest first */
    bool has_rpath;
    bool has_runpath;
    struct object *dep[MAX_NEEDED];
    int ndep;
    u64 seg_lo[16], seg_hi[16]; /* mapped PT_LOAD spans, for dlclose */
    int nseg;
    u64 init_fn, fini_fn;
    u64 init_array, init_sz;
    u64 fini_array, fini_sz;
    u64 relro_vaddr; /* PT_GNU_RELRO p_vaddr, 0 when the object has none */
    u64 relro_size;
    bool bind_now; /* DT_BIND_NOW/DF_BIND_NOW/DF_1_NOW; binding is eager anyway */
    u64 needed[MAX_NEEDED]; /* DT_NEEDED values, resolved against strtab */
    int nneeded;
    bool queued; /* already in the BFS worklist */
};

static struct object g_obj[MAX_OBJS];
static int g_nobj;

/* Program header table of the object currently being loaded.  128 entries
 * is 7 KiB -- far more than the 16 KiB stack can spare -- and only one
 * object is ever read at a time. */
static Elf64_Phdr g_ph[128];

/* ---- small helpers --------------------------------------------------- *
 * No libc exists to reach for, and the compiler may lower memcmp/memcpy
 * into calls that would then be undefined, so everything here is written
 * out rather than borrowed. */

/* ---- dlopen transaction state ---------------------------------------- */

#define TLS_SURPLUS (64u << 10) /* room for dlopen'ed TLS blocks */
#define DL_MAX_TXN 4            /* nested dlopen from a constructor */

static struct dl_jmp *g_dl_jmp; /* non-NULL only while ldso_dlopen runs */
static char g_dl_err[128];
static int g_dl_fd = -1; /* open() fd of the object being mapped */
static u64 g_tls_area;      /* base of the one static TLS mapping */
static u64 g_tls_total;     /* TP offset inside that mapping */
static u64 g_tls_cursor;    /* absolute top of the free surplus */
static u64 g_tls_surplus_lo; /* absolute bottom of the free surplus */
static u64 g_tls_tp;

/* Everything a failed dlopen has to undo.  These live in a static array,
 * not on the stack: a longjmp makes non-volatile locals of the setjmp'ing
 * frame indeterminate, while objects with static storage are untouched. */
struct dl_txn {
    struct dl_jmp jmp;
    struct dl_jmp *prev;
    struct object *added[MAX_OBJS];
    int nadded;
    int nobj_entry;
    u64 tls_cursor;
};
static struct dl_txn g_txn[DL_MAX_TXN];
static int g_txn_depth;

static void dl_err_set(const char *what, const char *arg)
{
    u64 i = 0, cap = sizeof(g_dl_err) - 1;
    while (what && what[i] && i < cap) {
        g_dl_err[i] = what[i];
        i++;
    }
    if (arg) {
        if (i < cap) g_dl_err[i++] = ' ';
        for (u64 k = 0; arg[k] && i < cap; k++) g_dl_err[i++] = arg[k];
    }
    g_dl_err[i] = 0;
}

__attribute__((noreturn)) static void fail(const char *what, const char *arg)
{
    /* A dlopen failure must reach the caller, not kill the process. */
    if (g_dl_jmp) {
        dl_err_set(what, arg);
        dl_longjmp(g_dl_jmp);
    }
    kwrite(2, "ld.so: ", 7);
    kwrite(2, what, xstrlen(what));
    if (arg) {
        kwrite(2, " ", 1);
        kwrite(2, arg, xstrlen(arg));
    }
    kwrite(2, "\n", 1);
    kexit(127);
    for (;;) { } /* SYS_exit does not return; this keeps noreturn honest */
}

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void copy_path(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    while (src[i]) {
        if (i + 1 >= cap) fail("path too long", src);
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

/* Decimal rendering for diagnostics: xprintf() writes to stdout on its own,
 * and a failed load has to reach stderr as one line. */
static void dec(char *dst, u64 v)
{
    char tmp[24];
    int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    int i = 0;
    while (n) dst[i++] = tmp[--n];
    dst[i] = 0;
}

/* Join one directory and one name, tolerating a trailing slash in `dir`.
 * False means "does not fit"; the caller simply tries the next candidate. */
static bool join_path(char *dst, size_t cap, const char *dir, size_t dlen,
                      const char *name)
{
    size_t i = 0;
    if (!dlen) return false;
    while (i < dlen) {
        if (i + 1 >= cap) return false;
        dst[i] = dir[i];
        i++;
    }
    if (dst[i - 1] != '/') {
        if (i + 1 >= cap) return false;
        dst[i++] = '/';
    }
    for (size_t k = 0; name[k]; k++) {
        if (i + 1 >= cap) return false;
        dst[i++] = name[k];
    }
    dst[i] = 0;
    return true;
}

/* A candidate must exist before it is handed to map_object(), which treats
 * a failed open as fatal.  The probe is one open/close: the loader runs
 * once per object, not per syscall. */
static bool file_exists(const char *path)
{
    int fd = kopen(path, 0);
    if (fd < 0) return false;
    kclose(fd);
    return true;
}

/* Try a colon-separated directory list.  Empty components are skipped:
 * they would mean the current directory, which this loader never searches. */
static bool try_path_list(const char *list, const char *name,
                          char *dst, size_t cap)
{
    const char *p = list;
    while (p && *p) {
        const char *end = p;
        while (*end && *end != ':') end++;
        if (end > p && join_path(dst, cap, p, (size_t)(end - p), name) &&
            file_exists(dst))
            return true;
        p = *end ? end + 1 : end;
    }
    return false;
}

/* Resolve a DT_NEEDED name for `o`:
 *   1. absolute names are used as-is;
 *   2. DT_RUNPATH, when present, is the whole search path (RPATH is ignored);
 *   3. otherwise this object's DT_RPATH, then the ancestors' RPATH chain;
 *   4. finally the loader's own directory.
 * RUNPATH is deliberately not inherited: it describes one object's direct
 * dependencies, while RPATH is part of the loading chain. */
static bool resolve_child(const struct object *o, const char *name,
                          char *dst, size_t cap)
{
    if (name[0] == '/') {
        copy_path(dst, cap, name);
        return true;
    }
    if (o->has_runpath && try_path_list(o->runpath, name, dst, cap))
        return true;
    if (!o->has_runpath) {
        if (o->has_rpath && try_path_list(o->rpath, name, dst, cap))
            return true;
        if (o->rpath_chain[0] && try_path_list(o->rpath_chain, name, dst, cap))
            return true;
    }
    return try_path_list(LIB_DIR, name, dst, cap);
}

/* A child loaded through `parent` inherits the parent's RPATH chain.  The
 * first edge that loads an object decides its chain; a later edge to the
 * same object does not rewrite it (the object is already mapped). */
static void inherit_rpath(struct object *child, const struct object *parent)
{
    size_t n = 0;
    if (parent->has_rpath) {
        for (size_t i = 0; parent->rpath[i] && n + 1 < sizeof child->rpath_chain; i++)
            child->rpath_chain[n++] = parent->rpath[i];
    }
    if (parent->rpath_chain[0]) {
        if (n && n + 1 < sizeof child->rpath_chain)
            child->rpath_chain[n++] = ':';
        for (size_t i = 0; parent->rpath_chain[i] && n + 1 < sizeof child->rpath_chain; i++)
            child->rpath_chain[n++] = parent->rpath_chain[i];
    }
    child->rpath_chain[n] = 0;
}

/* ---- symbol resolution ----------------------------------------------- */

/* The djb2-style hash GNU tables use: h = h * 33 + byte. */
static u32 gnu_hash(const char *name)
{
    u32 h = 5381;
    while (*name) h = h * 33 + (unsigned char)*name++;
    return h;
}

/* A GNU hash table stores no symbol count: buckets point at the first
 * symbol of a chain and the chain ends where an entry has its LSB set.
 * DT_HASH's nchain, when present, is the authoritative upper bound; without
 * it a hard cap keeps a malformed table from walking out of the mapping. */
#define GNU_HASH_MAX_SYMS (1u << 20)

static u64 gnu_nsyms(const Elf64_GnuHash *h, const char *path)
{
    if (!h->nbuckets || !h->bloom_size || h->nbuckets > GNU_HASH_MAX_SYMS ||
        h->bloom_size > GNU_HASH_MAX_SYMS)
        fail("malformed GNU hash header", path);
    if (h->symoffset == 0 || h->symoffset >= GNU_HASH_MAX_SYMS)
        fail("malformed GNU hash symoffset", path);

    const u64 *bloom = (const u64 *)(h + 1);
    const u32 *buckets = (const u32 *)(bloom + h->bloom_size);
    const u32 *chain = buckets + h->nbuckets;

    u32 maxb = 0;
    for (u32 i = 0; i < h->nbuckets; i++) {
        u32 b = buckets[i];
        if (b && b < h->symoffset)
            fail("GNU hash bucket before symoffset", path);
        if (b > maxb) maxb = b;
    }
    if (!maxb) return h->symoffset;

    u64 n = maxb;
    for (;;) {
        if (n >= GNU_HASH_MAX_SYMS) fail("GNU hash chain too long", path);
        u32 c = chain[n - h->symoffset];
        n++;
        if (c & 1) break;
    }
    return n;
}

/* Version names.  A reference to a DEFINED symbol takes its version from
 * this object's Verdef; an undefined reference takes it from Verneed.  Both
 * walks are bounded by the DT_*NUM count (or a hard cap when it is
 * missing) and every string offset is checked against DT_STRSZ. */
static const char *verdef_name(const struct object *o, u16 want)
{
    if (!o->verdef || !o->strtab) return 0;
    const u8 *base = (const u8 *)o->verdef;
    u64 off = 0;
    u64 cap = o->nverdef ? o->nverdef : 64;
    for (u64 n = 0; n < cap; n++) {
        const Elf64_Verdef *d = (const Elf64_Verdef *)(base + off);
        if (d->vd_version != 1) return 0;
        if (d->vd_ndx == want && d->vd_cnt) {
            const Elf64_Verdaux *a =
                (const Elf64_Verdaux *)((const u8 *)d + d->vd_aux);
            if (o->strsz && a->vda_name >= o->strsz) return 0;
            return o->strtab + a->vda_name;
        }
        if (!d->vd_next) break;
        off += d->vd_next;
    }
    return 0;
}

static const char *verneed_name(const struct object *o, u16 want)
{
    if (!o->verneed || !o->strtab) return 0;
    const u8 *base = (const u8 *)o->verneed;
    u64 off = 0;
    u64 cap = o->nverneed ? o->nverneed : 64;
    for (u64 n = 0; n < cap; n++) {
        const Elf64_Verneed *v = (const Elf64_Verneed *)(base + off);
        if (v->vn_version != 1) return 0;
        u64 aoff = 0;
        u64 acap = v->vn_cnt ? v->vn_cnt : 64;
        for (u64 k = 0; k < acap; k++) {
            const Elf64_Vernaux *a =
                (const Elf64_Vernaux *)((const u8 *)v + v->vn_aux + aoff);
            if (a->vna_other == want) {
                if (o->strsz && a->vna_name >= o->strsz) return 0;
                return o->strtab + a->vna_name;
            }
            if (!a->vna_next) break;
            aoff += a->vna_next;
        }
        if (!v->vn_next) break;
        off += v->vn_next;
    }
    return 0;
}

/* Candidate j in object o: name, visibility and version must all agree.
 * `ver` NULL means an unversioned reference, which binds to the base
 * (index <= 1) or to the default definition (hidden bit clear); a hidden
 * definition is reachable only through an explicit version reference. */
static bool sym_matches(const struct object *o, u64 j, const char *name,
                        const char *ver)
{
    const Elf64_Sym *s = &o->syms[j];
    if (s->st_shndx == SHN_UNDEF) return false;
    if (ELF64_ST_BIND(s->st_info) == STB_LOCAL) return false;
    u8 vis = ELF64_ST_VISIBILITY(s->st_other);
    if (vis == STV_HIDDEN || vis == STV_INTERNAL) return false;
    if (o->strsz && s->st_name >= o->strsz) return false;
    if (!streq(name, o->strtab + s->st_name)) return false;

    u16 vs = o->versym ? o->versym[j] : 0;
    u16 idx = vs & VERSYM_VERSION;
    if (!ver) return idx <= 1 || !(vs & VERSYM_HIDDEN);
    if (idx <= 1) return false;
    const char *vn = verdef_name(o, idx);
    return vn && streq(vn, ver);
}

/* What a lookup found: the defining object and the symbol's raw st_value.
 * For an ordinary symbol that is an offset into the object (add `base` for
 * the address); for a TLS symbol it is the offset inside that module's TLS
 * block, which is why the caller must know which object it came from. */
struct symbol_ref {
    const struct object *obj;
    u64 value;
    bool tls; /* STT_TLS: value is an offset into the module's TLS block */
};

static bool object_lookup(const struct object *o, const char *name,
                          const char *ver, struct symbol_ref *out)
{
    if (!o->syms || !o->strtab || !o->nsyms) return false;

    if (o->gnu) {
        const Elf64_GnuHash *h = o->gnu;
        const u64 *bloom = (const u64 *)(h + 1);
        const u32 *buckets = (const u32 *)(bloom + h->bloom_size);
        const u32 *chain = buckets + h->nbuckets;
        u32 hash = gnu_hash(name);

        /* Symbols below symoffset are not in the hash at all. */
        for (u64 j = 1; j < h->symoffset && j < o->nsyms; j++)
            if (sym_matches(o, j, name, ver)) {
                out->obj = o;
                out->value = o->syms[j].st_value;
                out->tls = ELF64_ST_TYPE(o->syms[j].st_info) == STT_TLS;
                return true;
            }

        u64 word = bloom[(hash / 64) % h->bloom_size];
        if (!(word & (1ull << (hash % 64))) ||
            !(word & (1ull << ((hash >> h->bloom_shift) % 64))))
            return false;
        u32 b = buckets[hash % h->nbuckets];
        if (!b) return false;
        for (u64 j = b; j < o->nsyms; j++) {
            u32 c = chain[j - h->symoffset];
            /* A name match is not enough: the same name appears once per
             * version, so a version mismatch must keep walking the chain. */
            if ((c | 1) == (hash | 1) && sym_matches(o, j, name, ver)) {
                out->obj = o;
                out->value = o->syms[j].st_value;
                out->tls = ELF64_ST_TYPE(o->syms[j].st_info) == STT_TLS;
                return true;
            }
            if (c & 1) break;
        }
        return false;
    }

    /* No GNU table: SYSV nchain bounds the linear scan (index 0 is the
     * ELF-mandated undefined placeholder, never a definition). */
    for (u64 j = 1; j < o->nsyms; j++)
        if (sym_matches(o, j, name, ver)) {
            out->obj = o;
            out->value = o->syms[j].st_value;
            out->tls = ELF64_ST_TYPE(o->syms[j].st_info) == STT_TLS;
            return true;
        }
    return false;
}

/* First definition of `name` in the global scope, searching the program
 * first and then the BFS dependency order.  Only GLOBAL/WEAK symbols are
 * visible: a local or hidden symbol with the same name must never win a
 * GLOB_DAT lookup.
 *
 * A dlopen'ed object resolves against the global scope first (the program
 * and every RTLD_GLOBAL object, in load order), then against its own group
 * -- the dlopen root and its DT_NEEDED closure.  RTLD_LOCAL exists exactly
 * to keep that second set out of everyone else's view, so it is only ever
 * reached through g_scope_root, which relocate() points at the group being
 * processed. */
static struct object *g_scope_root; /* group searched after the globals */

static bool closure_lookup(struct object *root, const char *name,
                           const char *ver, struct symbol_ref *out)
{
    if (!root) return false;
    struct object *q[MAX_OBJS];
    int head = 0, tail = 0;
    q[tail++] = root;
    while (head < tail) {
        struct object *o = q[head++];
        if (o->used && object_lookup(o, name, ver, out)) return true;
        for (int k = 0; k < o->ndep; k++) {
            struct object *c = o->dep[k];
            bool seen = false;
            for (int m = 0; m < tail; m++)
                if (q[m] == c) {
                    seen = true;
                    break;
                }
            if (seen) continue;
            if (tail == MAX_OBJS) fail("dependency graph overflow", o->path);
            q[tail++] = c;
        }
    }
    return false;
}

static bool lookup(const char *name, const char *ver, struct symbol_ref *out)
{
    for (int i = 0; i < g_nobj; i++) {
        if (!g_obj[i].used || !g_obj[i].global) continue;
        if (object_lookup(&g_obj[i], name, ver, out)) return true;
    }
    return closure_lookup(g_scope_root, name, ver, out);
}

/* Resolve the symbol a relocation names, including its version request.
 * A weak undefined reference resolves to "not found" (the caller writes
 * zero); a strong one is a link-time promise this loader must keep. */
static bool resolve(struct object *o, const Elf64_Rela *r,
                    struct symbol_ref *out)
{
    u32 idx = ELF64_R_SYM(r->r_info);
    /* The count comes from SYSV nchain or the GNU-hash chain walk; an
     * object with neither cannot be searched at all. */
    if (!o->syms || !o->strtab || idx >= o->nsyms)
        fail("relocation names a symbol outside the table", o->path);
    const Elf64_Sym *s = &o->syms[idx];
    if (o->strsz && s->st_name >= o->strsz)
        fail("symbol name outside dynstr", o->path);
    const char *name = o->strtab + s->st_name;

    /* A versioned reference names its version through its own versym
     * index: Verdef for a symbol this object defines, Verneed for one it
     * imports.  The hidden bit is only meaningful on definitions. */
    const char *ver = 0;
    if (o->versym) {
        u16 vi = o->versym[idx] & VERSYM_VERSION;
        if (vi > 1) {
            ver = s->st_shndx != SHN_UNDEF ? verdef_name(o, vi)
                                           : verneed_name(o, vi);
            if (!ver) fail("version index outside version tables", o->path);
        }
    }

    /* A protected definition in the referencing object is not preemptible:
     * bind it to itself even when an earlier global object defines the
     * same name.  This is the one visibility rule object_lookup() cannot
     * express, because it only sees one object at a time. */
    if (s->st_shndx != SHN_UNDEF &&
        ELF64_ST_VISIBILITY(s->st_other) == STV_PROTECTED) {
        out->obj = o;
        out->value = s->st_value;
        out->tls = ELF64_ST_TYPE(s->st_info) == STT_TLS;
        return true;
    }

    if (!lookup(name, ver, out)) {
        out->obj = 0;
        out->value = 0;
        if (ELF64_ST_BIND(s->st_info) != STB_WEAK)
            fail("undefined symbol", name);
        return false;
    }
    return true;
}

/* A TLS relocation must name a symbol in an object that HAS a TLS block;
 * otherwise the module id / TP offset would silently describe nothing. */
static void require_tls(const struct object *o, const struct symbol_ref *sr,
                        const char *path)
{
    if (!sr->obj || !sr->obj->tls_memsz)
        fail("TLS relocation against a non-TLS symbol", path);
}

static void apply(struct object *o, const Elf64_Rela *r)
{
    u32 type = ELF64_R_TYPE(r->r_info);
    u64 *where = (u64 *)(o->base + r->r_offset);

    switch (type) {
    case R_X86_64_RELATIVE:
        /* No symbol involved: the object fixing up its own pointers, which
         * is the only relocation an ET_DYN image needs for its own data. */
        *where = o->base + (u64)r->r_addend;
        break;
    case R_X86_64_GLOB_DAT:
    case R_X86_64_JUMP_SLOT:
    case R_X86_64_64: {
        struct symbol_ref sr;
        bool found = resolve(o, r, &sr);
        u64 v = found ? sr.obj->base + sr.value : 0;
        if (type == R_X86_64_64) v += (u64)r->r_addend;
        *where = v;
        break;
    }
    case R_X86_64_DTPMOD64: {
        /* STN_UNDEF here is the psABI's "this very module": lld emits it
         * for a module-local TLS variable (static __thread).  Looking up
         * an empty symbol name would fail a perfectly valid object. */
        if (ELF64_R_SYM(r->r_info) == 0) {
            if (!o->tls_memsz)
                fail("DTPMOD on an object without TLS", o->path);
            *where = o->tls_id;
            break;
        }
        struct symbol_ref sr;
        bool found = resolve(o, r, &sr);
        u64 id = 0;
        if (found) {
            require_tls(o, &sr, o->path);
            id = sr.obj->tls_id;
        }
        *where = id;
        break;
    }
    case R_X86_64_DTPOFF64:
    case R_X86_64_DTPOFF32: {
        struct symbol_ref sr;
        bool found = resolve(o, r, &sr);
        u64 v = 0;
        if (found) {
            require_tls(o, &sr, o->path);
            v = sr.value + (u64)r->r_addend;
        }
        if (type == R_X86_64_DTPOFF32) *(u32 *)where = (u32)v;
        else *where = v;
        break;
    }
    case R_X86_64_TPOFF64:
    case R_X86_64_TPOFF32:
    case R_X86_64_GOTTPOFF: {
        struct symbol_ref sr;
        bool found = resolve(o, r, &sr);
        i64 v = 0;
        if (found) {
            require_tls(o, &sr, o->path);
            v = sr.obj->tls_tp_base + (i64)sr.value + r->r_addend;
        }
        if (type == R_X86_64_TPOFF32) *(u32 *)where = (u32)v;
        else *where = (u64)v;
        break;
    }
    case R_X86_64_TLSGD:
    case R_X86_64_TLSLD:
        /* The static linker turns these into GOT/PLT references; one that
         * survives describes a code sequence this loader cannot patch. */
        fail("TLSGD/TLSLD survived static linking", o->path);
    case R_X86_64_TLSDESC:
    case R_X86_64_GOTPC32_TLSDESC:
    case R_X86_64_TLSDESC_CALL:
        fail("TLSDESC unsupported (link with -mtls-dialect=gnu)", o->path);
    case R_X86_64_COPY:
        fail("R_X86_64_COPY is not supported (link with -fPIC GOT)", o->path);
    default: {
        char nb[24];
        dec(nb, type);
        fail("unsupported relocation type", nb);
    }
    }
}

__attribute__((noinline)) static void relocate(struct object *o)
{
    struct object *saved = g_scope_root;
    g_scope_root = o->group ? o->group : o;
    for (u64 i = 0; i < o->nrela; i++) apply(o, &o->rela[i]);
    for (u64 i = 0; i < o->nplt; i++) apply(o, &o->plt[i]);
    g_scope_root = saved;
}

/* Record PT_GNU_RELRO and prove the page-rounded range lies inside ONE
 * writable, non-executable PT_LOAD.  Rounding matters: p_vaddr is rarely
 * page-aligned, and the bytes sharing its first page are .data.rel.ro --
 * dead after relocation too, which is why every real linker places the
 * segment so the rounded range stays inside the RW load.  A file whose
 * rounded range escapes that load is malformed, and sealing it would make
 * .text unwritable-but-also-unexecutable or corrupt a neighbour. */
static void find_relro(struct object *o, const Elf64_Phdr *ph, int n)
{
    o->relro_vaddr = 0;
    o->relro_size = 0;
    for (int i = 0; i < n; i++) {
        if (ph[i].p_type != PT_GNU_RELRO) continue;
        if (!ph[i].p_memsz ||
            ph[i].p_vaddr + ph[i].p_memsz <= ph[i].p_vaddr)
            return;
        u64 rs = ph[i].p_vaddr & ~(PAGE_SIZE - 1);
        u64 re = (ph[i].p_vaddr + ph[i].p_memsz + PAGE_SIZE - 1) &
                 ~(PAGE_SIZE - 1);
        bool inside = false;
        for (int j = 0; j < n; j++) {
            const Elf64_Phdr *s = &ph[j];
            if (s->p_type != PT_LOAD || !(s->p_flags & PF_W) ||
                (s->p_flags & PF_X))
                continue;
            u64 ls = s->p_vaddr & ~(PAGE_SIZE - 1);
            u64 le = (s->p_vaddr + s->p_memsz + PAGE_SIZE - 1) &
                     ~(PAGE_SIZE - 1);
            if (rs >= ls && re <= le) {
                inside = true;
                break;
            }
        }
        if (!inside)
            fail("PT_GNU_RELRO outside a writable non-exec segment", o->path);
        o->relro_vaddr = ph[i].p_vaddr;
        o->relro_size = ph[i].p_memsz;
        return;
    }
}

/* Record PT_TLS and prove its template lies in a loadable segment: the
 * loader copies p_filesz bytes from base + p_vaddr, so a template outside
 * the mapped image would read whatever happens to be there.  Alignment
 * must divide a page -- every real linker uses 4/8/16/4096, and an
 * unsupported one has to fail rather than produce a block the code's
 * fixed %fs: offset cannot address. */
static void find_tls(struct object *o, const Elf64_Phdr *ph, int n)
{
    o->tls_vaddr = 0;
    o->tls_filesz = 0;
    o->tls_memsz = 0;
    o->tls_align = 0;
    for (int i = 0; i < n; i++) {
        const Elf64_Phdr *p = &ph[i];
        if (p->p_type != PT_TLS) continue;
        if (!p->p_memsz || p->p_filesz > p->p_memsz ||
            p->p_vaddr + p->p_memsz <= p->p_vaddr)
            fail("malformed PT_TLS", o->path);
        if (p->p_memsz > (1u << 24)) fail("TLS block too large", o->path);
        u64 a = p->p_align ? p->p_align : 1;
        if ((a & (a - 1)) != 0 || a > PAGE_SIZE)
            fail("unsupported PT_TLS alignment", o->path);

        bool inside = false;
        for (int j = 0; j < n; j++) {
            const Elf64_Phdr *s = &ph[j];
            if (s->p_type != PT_LOAD) continue;
            u64 ls = s->p_vaddr & ~(PAGE_SIZE - 1);
            u64 le = (s->p_vaddr + s->p_memsz + PAGE_SIZE - 1) &
                     ~(PAGE_SIZE - 1);
            u64 ts = p->p_vaddr & ~(PAGE_SIZE - 1);
            u64 te = (p->p_vaddr + p->p_memsz + PAGE_SIZE - 1) &
                     ~(PAGE_SIZE - 1);
            if (ts >= ls && te <= le) {
                inside = true;
                break;
            }
        }
        if (!inside) fail("PT_TLS outside a loadable segment", o->path);
        o->tls_vaddr = p->p_vaddr;
        o->tls_filesz = p->p_filesz;
        o->tls_memsz = p->p_memsz;
        o->tls_align = a;
        return;
    }
}

/* Every object has been relocated: the linker's "these pages are dead
 * after relocation" promise can now be enforced.  mprotect needs a
 * page-aligned start, and the natural rounding is OUTWARD (glibc does the
 * same): p_vaddr is rarely page-aligned and the bytes sharing its first
 * page are .data.rel.ro, which must stay read-only too.  find_relro()
 * already proved the rounded range stays inside one writable PT_LOAD. */
static void seal_relro(const struct object *o)
{
    if (!o->relro_size) return;
    u64 start = (o->base + o->relro_vaddr) & ~(PAGE_SIZE - 1);
    u64 end = (o->base + o->relro_vaddr + o->relro_size + PAGE_SIZE - 1) &
              ~(PAGE_SIZE - 1);
    if (end <= start) return;
    if (kmprotect((long)start, (long)(end - start), LNXRM_PROT_READ) < 0)
        fail("cannot seal PT_GNU_RELRO", o->path);
}

/* ---- dynamic section -------------------------------------------------- */

/* Read the metadata and DT_NEEDED offsets only.  Mapping the children is
 * the BFS closure's job (load_closure), so that the symbol scope order is
 * program -> direct dependencies -> their dependencies, the same order the
 * static linker used. */
static void parse_dynamic(struct object *o)
{
    u64 hash = 0, strtab = 0, strsz = 0, symtab = 0;
    u64 rela = 0, relasz = 0, jmprel = 0, pltrelsz = 0;
    u64 pltrel = 0, dflags = 0, dflags1 = 0;
    u64 gnu = 0, versym = 0, verdef = 0, verdefnum = 0;
    u64 verneed = 0, verneednum = 0;
    u64 soname = 0, init = 0, fini = 0, init_array = 0, init_sz = 0;
    u64 fini_array = 0, fini_sz = 0;
    u64 rpath = 0, runpath = 0;
    bool have_jmprel = false;

    o->nneeded = 0;
    o->bind_now = false;

    for (const Elf64_Dyn *d = o->dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_NEEDED:
            /* d_val is an offset into .dynstr, not an address.  Storing the
             * offset (rather than resolving it here) keeps this pass free
             * of string reads until DT_STRTAB/DT_STRSZ are known. */
            if (o->nneeded == MAX_NEEDED)
                fail("too many DT_NEEDED entries", o->path);
            o->needed[o->nneeded++] = d->d_un.d_val;
            break;
        /* Every pointer tag is relative to the object's link base, which
         * is what `base` is: 0 for a program linked at absolute addresses,
         * the load bias for anything linked at 0. */
        case DT_HASH:     hash = o->base + d->d_un.d_ptr; break;
        case DT_STRTAB:   strtab = o->base + d->d_un.d_ptr; break;
        case DT_STRSZ:    strsz = d->d_un.d_val; break;
        case DT_SYMTAB:   symtab = o->base + d->d_un.d_ptr; break;
        case DT_RELA:     rela = o->base + d->d_un.d_ptr; break;
        case DT_RELASZ:   relasz = d->d_un.d_val; break;
        case DT_JMPREL:
            jmprel = o->base + d->d_un.d_ptr;
            have_jmprel = true;
            break;
        case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
        case DT_PLTREL:   pltrel = d->d_un.d_val; break;
        case DT_BIND_NOW: o->bind_now = true; break;
        case DT_FLAGS:    dflags = d->d_un.d_val; break;
        case DT_FLAGS_1:  dflags1 = d->d_un.d_val; break;
        case DT_GNU_HASH: gnu = o->base + d->d_un.d_ptr; break;
        case DT_VERSYM:   versym = o->base + d->d_un.d_ptr; break;
        case DT_VERDEF:   verdef = o->base + d->d_un.d_ptr; break;
        case DT_VERDEFNUM: verdefnum = d->d_un.d_val; break;
        case DT_VERNEED:  verneed = o->base + d->d_un.d_ptr; break;
        case DT_VERNEEDNUM: verneednum = d->d_un.d_val; break;
        case DT_SONAME:   soname = d->d_un.d_val; break;
        case DT_RPATH:    rpath = d->d_un.d_val; break;
        case DT_RUNPATH:  runpath = d->d_un.d_val; break;
        case DT_INIT:     init = o->base + d->d_un.d_ptr; break;
        case DT_FINI:     fini = o->base + d->d_un.d_ptr; break;
        case DT_INIT_ARRAY:   init_array = o->base + d->d_un.d_ptr; break;
        case DT_INIT_ARRAYSZ: init_sz = d->d_un.d_val; break;
        case DT_FINI_ARRAY:   fini_array = o->base + d->d_un.d_ptr; break;
        case DT_FINI_ARRAYSZ: fini_sz = d->d_un.d_val; break;
        default: break; /* DT_DEBUG and anything this loader does not use */
        }
    }
    o->bind_now = o->bind_now || (dflags & DF_BIND_NOW) != 0 ||
                  (dflags1 & DF_1_NOW) != 0;

    /* Eager binding is this loader's only mode, but it is only safe to seal
     * RELRO afterwards if every PLT slot really was represented: a missing
     * or truncated table would leave a GOT slot unwritten and then make it
     * unwritable, turning the first call through it into a jump to zero. */
    if (have_jmprel != (pltrelsz != 0))
        fail("DT_JMPREL and DT_PLTRELSZ disagree", o->path);
    if (pltrelsz % sizeof(Elf64_Rela))
        fail("DT_PLTRELSZ is not a multiple of Elf64_Rela", o->path);
    if (pltrelsz && pltrel != DT_RELA)
        fail("DT_PLTREL is not DT_RELA", o->path);

    o->strtab = (const char *)strtab;
    o->strsz = strsz;
    o->syms = (const Elf64_Sym *)symtab;
    o->gnu = (const Elf64_GnuHash *)gnu;
    o->versym = (const u16 *)versym;
    o->verdef = (const Elf64_Verdef *)verdef;
    o->nverdef = verdefnum;
    o->verneed = (const Elf64_Verneed *)verneed;
    o->nverneed = verneednum;
    o->init_fn = init;
    o->fini_fn = fini;
    o->init_array = init_array;
    o->init_sz = init_sz;
    o->fini_array = fini_array;
    o->fini_sz = fini_sz;
    if (soname && o->strtab && (!strsz || soname < strsz))
        copy_path(o->soname, sizeof o->soname, o->strtab + soname);

    /* DT_RPATH and DT_RUNPATH are string-table offsets, bounded the same
     * way as every other dynstr reference.  An object that carries both
     * keeps both; resolve_child() decides which one applies. */
    o->has_rpath = false;
    o->has_runpath = false;
    o->rpath[0] = 0;
    o->runpath[0] = 0;
    if (rpath && o->strtab && (!strsz || rpath < strsz)) {
        copy_path(o->rpath, sizeof o->rpath, o->strtab + rpath);
        o->has_rpath = true;
    }
    if (runpath && o->strtab && (!strsz || runpath < strsz)) {
        copy_path(o->runpath, sizeof o->runpath, o->strtab + runpath);
        o->has_runpath = true;
    }

    /* SYSV nchain is authoritative when present; a GNU-only object gets
     * its count from the chain walk.  Taking the larger of the two keeps a
     * mixed-hash binary searchable whichever table it was linked with. */
    u64 sysv_nsyms = hash ? ((const Elf64_Hash *)hash)->nchain : 0;
    u64 gnu_nsyms_v = gnu ? gnu_nsyms((const Elf64_GnuHash *)gnu, o->path) : 0;
    o->nsyms = sysv_nsyms > gnu_nsyms_v ? sysv_nsyms : gnu_nsyms_v;
    o->rela = (const Elf64_Rela *)rela;
    o->nrela = relasz / sizeof(Elf64_Rela);
    o->plt = (const Elf64_Rela *)jmprel;
    o->nplt = pltrelsz / sizeof(Elf64_Rela);
}

/* ---- loading ---------------------------------------------------------- */

static struct object *find_object(const char *path)
{
    for (int i = 0; i < g_nobj; i++) {
        if (!g_obj[i].used) continue;
        if (streq(g_obj[i].path, path)) return &g_obj[i];
        /* A dlopen() may name the library by its DT_SONAME instead of the
         * path the first load used. */
        if (g_obj[i].soname[0] && streq(g_obj[i].soname, path))
            return &g_obj[i];
    }
    return NULL;
}

static struct object *map_object(const char *path)
{
    struct object *existing = find_object(path);
    if (existing) return existing;
    if (g_nobj == MAX_OBJS) fail("too many shared objects", path);

    int fd = kopen(path, 0); /* O_RDONLY: this kernel's open takes no mode */
    if (fd < 0) fail("cannot open", path);
    g_dl_fd = fd; /* rollback closes it if a later step fails */

    Elf64_Ehdr eh;
    if (kread(fd, &eh, sizeof eh) != (long)sizeof eh) fail("truncated ELF header", path);
    if (eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' ||
        eh.e_ident[3] != 'F' || eh.e_ident[4] != 2)
        fail("not an ELF64 object", path);
    if (eh.e_type != 3) /* ET_DYN: a shared object, not a program */
        fail("not a shared object", path);
    if (eh.e_phnum == 0 || eh.e_phnum > 128) fail("implausible header count", path);

    /* The whole table in one read: a short read IS the bounds check -- it
     * means the file ends inside the table. */
    size_t phbytes = (size_t)eh.e_phnum * sizeof(Elf64_Phdr);
    if (klseek(fd, (long)eh.e_phoff, LNXRM_SEEK_SET) < 0 ||
        kread(fd, g_ph, phbytes) != (long)phbytes)
        fail("truncated program headers", path);

    /* Span the object occupies.  ET_DYN is linked at 0, so this is also
     * the size of the hole that has to be found free. */
    u64 lo = 0, hi = 0;
    int seen = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        const Elf64_Phdr *p = &g_ph[i];
        if (p->p_type != PT_LOAD) continue;
        if (p->p_memsz == 0 || p->p_vaddr + p->p_memsz <= p->p_vaddr) continue;
        u64 s = p->p_vaddr & ~(PAGE_SIZE - 1);
        u64 e = (p->p_vaddr + p->p_memsz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (!seen || s < lo) lo = s;
        if (e > hi) hi = e;
        seen = 1;
    }
    if (!seen || hi <= lo) fail("no loadable segments", path);

    /* Reserve the span in one call -- the kernel guarantees that range is
     * free -- and hand it straight back.  MAP_FIXED refuses to map over
     * anything, so every segment below has to land in genuinely empty
     * space: a collision fails loudly instead of overwriting whatever was
     * already there.  Nothing else runs between the two calls, so the hole
     * cannot be taken in between. */
    long res = kmmap((long)(hi - lo), LNXRM_PROT_NONE);
    if (res < 0) fail("cannot reserve address space", path);
    if (kmunmap(res, (long)(hi - lo)) < 0) fail("cannot release reservation", path);
    u64 base = (u64)res - lo; /* link address 0 lands at `base` */

    /* A dlclose()'d slot is reused by the next dlopen, so repeated cycles
     * do not run out of objects.  gen is bumped on every use: a handle to
     * the old tenant can then never be mistaken for one to the new. */
    struct object *o = 0;
    for (int i = 0; i < g_nobj; i++)
        if (!g_obj[i].used) {
            o = &g_obj[i];
            break;
        }
    if (!o) {
        if (g_nobj == MAX_OBJS) fail("too many shared objects", path);
        o = &g_obj[g_nobj++];
    }

    /* Mark the slot live and enroll it in the open transaction before any
     * step that can fail, so a rollback always knows to unmap it. */
    o->used = true;
    o->nseg = 0;
    o->ndep = 0;
    o->tls_id = 0;
    o->gen++;
    o->handle.magic = DL_HANDLE_MAGIC;
    o->handle.gen = o->gen;
    o->handle.obj = o;
    if (g_txn_depth) {
        struct dl_txn *t = &g_txn[g_txn_depth - 1];
        if (t->nadded == MAX_OBJS) fail("too many shared objects", path);
        t->added[t->nadded++] = o;
    }

    copy_path(o->path, sizeof o->path, path);
    o->base = base;
    o->dyn = 0;
    o->syms = 0;
    o->strtab = 0;
    o->strsz = 0;
    o->nsyms = 0;
    o->rela = 0;
    o->nrela = 0;
    o->plt = 0;
    o->nplt = 0;
    o->relro_vaddr = 0;
    o->relro_size = 0;
    o->nneeded = 0;
    o->queued = false;
    o->refcnt = 0;
    o->permanent = false;
    o->nodelete = false;
    o->global = false;
    o->inited = false;
    o->group = 0;
    o->soname[0] = 0;
    o->rpath[0] = 0;
    o->runpath[0] = 0;
    o->rpath_chain[0] = 0;
    o->has_rpath = false;
    o->has_runpath = false;
    o->init_fn = o->fini_fn = 0;
    o->init_array = o->init_sz = 0;
    o->fini_array = o->fini_sz = 0;
    o->tls_off = 0;
    o->tls_tp_base = 0;

    for (int i = 0; i < eh.e_phnum; i++) {
        const Elf64_Phdr *p = &g_ph[i];
        if (p->p_type != PT_LOAD) continue;
        if (p->p_memsz == 0 || p->p_vaddr + p->p_memsz <= p->p_vaddr) continue;

        u64 s = p->p_vaddr & ~(PAGE_SIZE - 1);
        u64 e = (p->p_vaddr + p->p_memsz + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        int prot = 0;
        if (p->p_flags & PF_R) prot |= LNXRM_PROT_READ;
        if (p->p_flags & PF_W) prot |= LNXRM_PROT_WRITE;
        if (p->p_flags & PF_X) prot |= LNXRM_PROT_EXEC;

        /* offset is the file's page containing p_offset; because ELF keeps
         * p_vaddr ≡ p_offset (mod page), the byte at p_offset still lands
         * at base + p_vaddr.  Bytes past EOF read as zero, which is how
         * the BSS tail of a segment gets filled. */
        if (kmmap_fixed((long)(base + s), (long)(e - s), prot,
                        LNXRM_MAP_PRIVATE | LNXRM_MAP_FIXED, fd,
                        (long)(p->p_offset & ~(PAGE_SIZE - 1))) < 0)
            fail("cannot map segment", path);

        /* p_memsz > p_filesz is the BSS tail.  The last page is still
         * file-backed, and the file usually has bytes there (section
         * headers, section names), so "past EOF reads zero" only covers
         * the case where the tail starts on a page boundary.  Zero the
         * tail explicitly; .bss always lives in a writable segment. */
        if ((p->p_flags & PF_W) && p->p_memsz > p->p_filesz) {
            u8 *z = (u8 *)(base + p->p_vaddr + p->p_filesz);
            for (u64 k = 0; k < p->p_memsz - p->p_filesz; k++)
                z[k] = 0;
        }
        if (o->nseg == 16) fail("too many loadable segments", path);
        o->seg_lo[o->nseg] = base + s;
        o->seg_hi[o->nseg] = base + e;
        o->nseg++;
    }
    kclose(fd);
    g_dl_fd = -1;

    /* The phdrs are still the static g_ph[] buffer read at the top. */
    find_relro(o, g_ph, eh.e_phnum);
    find_tls(o, g_ph, eh.e_phnum);

    /* PT_DYNAMIC sits inside a segment that is now mapped, so the object's
     * own metadata is read from memory rather than from the file. */
    for (int i = 0; i < eh.e_phnum; i++)
        if (g_ph[i].p_type == PT_DYNAMIC) {
            o->dyn = (const Elf64_Dyn *)(base + g_ph[i].p_vaddr);
            break;
        }
    if (!o->dyn) fail("shared object has no PT_DYNAMIC", path);

    parse_dynamic(o);
    return o;
}

/* Breadth-first closure: the program's direct DT_NEEDED entries are all
 * queued before any of their children, which is the global symbol scope
 * ELF specifies.  find_object() makes a dependency cycle terminate.  Each
 * edge is recorded so dlsym()/dlclose() can walk the same tree later. */
static void load_closure(struct object *prog)
{
    struct object *queue[MAX_OBJS];
    int head = 0, tail = 0;

    if (!prog->group) prog->group = prog;
    prog->queued = true;
    queue[tail++] = prog;

    while (head < tail) {
        struct object *o = queue[head++];
        for (int i = 0; i < o->nneeded; i++) {
            u64 off = o->needed[i];
            if (!o->strtab) fail("DT_NEEDED without DT_STRTAB", o->path);
            if (o->strsz && off >= o->strsz)
                fail("DT_NEEDED outside dynstr", o->path);

            char child[PATH_MAX];
            if (!resolve_child(o, o->strtab + off, child, sizeof child))
                fail("cannot open", o->strtab + off);

            struct object *c = find_object(child);
            if (!c) {
                c = map_object(child);
                inherit_rpath(c, o);
            }
            if (!c->group) c->group = prog->group;

            bool dup = false;
            for (int k = 0; k < o->ndep; k++)
                if (o->dep[k] == c) {
                    dup = true;
                    break;
                }
            if (!dup) {
                if (o->ndep == MAX_NEEDED)
                    fail("too many DT_NEEDED entries", o->path);
                o->dep[o->ndep++] = c;
            }

            if (!c->queued) {
                if (tail == MAX_OBJS) fail("too many shared objects", child);
                c->queued = true;
                queue[tail++] = c;
            }
        }
    }
}

/* Build the process's single static TLS block (x86-64 variant II).  The
 * main executable goes LAST, directly below the thread pointer, because
 * lld resolved its local-exec accesses to st_value - ALIGN_UP(memsz,
 * align).  Dependencies sit at the bottom.
 *
 * A TLS_SURPLUS gap is reserved between the dependency blocks and the main
 * block, and dlopen'ed modules are carved out of it top-down.  The gap has
 * to be BELOW the main block: the program's %fs offsets are fixed at link
 * time and only stay correct while its block still ends at TP.  Space is
 * never reclaimed -- a dlclose'd block stays reserved, which is why the
 * surplus exists at all.
 *
 * Module ids are 1-based object slots and module_base[] in the TCB holds
 * each block's TP-relative start, which is what __tls_get_addr() in
 * libulib reads.  tcb->nmod is the table capacity, so an id from a slot
 * reused after dlclose is still inside the range check. */
static void setup_tls(void)
{
    u64 dep_total = 0;
    for (int i = 1; i < g_nobj; i++) {
        struct object *o = &g_obj[i];
        if (!o->tls_memsz) continue;
        u64 a = o->tls_align;
        dep_total = (dep_total + a - 1) & ~(a - 1);
        o->tls_off = (i64)dep_total;
        dep_total += (o->tls_memsz + a - 1) & ~(a - 1);
    }

    u64 main_off = 0, main_total = 0;
    if (g_obj[0].tls_memsz) {
        struct object *o = &g_obj[0];
        u64 a = o->tls_align;
        main_total = (o->tls_memsz + a - 1) & ~(a - 1);
        /* Pad below the main block, never above it: TP must be 16-byte
         * aligned, and the adjustment is a multiple of the block's own
         * alignment because both main_total and 16 are. */
        main_off = (dep_total + TLS_SURPLUS + 15) & ~15ULL;
        main_off += (16 - ((main_off + main_total) & 15)) & 15;
        o->tls_off = (i64)main_off;
    } else {
        main_off = (dep_total + TLS_SURPLUS + 15) & ~15ULL;
    }
    u64 total = main_off + main_total; /* TP offset; already 16-aligned */

    u64 area = (u64)kmmap((long)(total + sizeof(struct lnxrm_tcb)),
                          LNXRM_PROT_READ | LNXRM_PROT_WRITE);
    if ((i64)area < 0) fail("cannot allocate the TLS block", 0);
    u64 tp = area + total;

    struct lnxrm_tcb *tcb = (struct lnxrm_tcb *)tp;
    tcb->self = tp;
    tcb->nmod = LNXRM_TLS_MAX_MODULES; /* ids 1 .. nmod-1 */

    for (int i = 0; i < g_nobj; i++) {
        struct object *o = &g_obj[i];
        o->tls_id = 0;
        o->tls_tp_base = 0;
        if (!o->tls_memsz) continue;
        o->tls_id = (u64)i + 1;
        u8 *dst = (u8 *)(area + (u64)o->tls_off);
        const u8 *src = (const u8 *)(o->base + o->tls_vaddr);
        for (u64 k = 0; k < o->tls_filesz; k++) dst[k] = src[k];
        for (u64 k = o->tls_filesz; k < o->tls_memsz; k++) dst[k] = 0;
        i64 base = (i64)o->tls_off - (i64)total;
        o->tls_tp_base = base;
        tcb->module_base[o->tls_id] = base;
    }

    g_tls_area = area;
    g_tls_total = total;
    g_tls_tp = tp;
    g_tls_cursor = area + main_off; /* carves downward */
    g_tls_surplus_lo = area + dep_total;

    if (karch_prctl(LNXRM_ARCH_SET_FS, tp) < 0)
        fail("cannot set the thread pointer", 0);
}

/* ---- dlopen / dlsym / dlclose ---------------------------------------- */

/* Run one init/fini entry.  0 and -1 are the linker's "empty slot"
 * markers: calling them would jump to unmapped memory. */
static void run_fn(u64 fn)
{
    if (!fn || fn == (u64)-1) return;
    ((void (*)(void))fn)();
}

static void run_init(struct object *o)
{
    if (o->inited) return;
    o->inited = true;
    run_fn(o->init_fn);
    for (u64 i = 0; i < o->init_sz / 8; i++)
        run_fn(((const u64 *)o->init_array)[i]);
}

static void run_fini(struct object *o)
{
    if (!o->inited) return;
    o->inited = false;
    for (u64 i = o->fini_sz / 8; i > 0; i--)
        run_fn(((const u64 *)o->fini_array)[i - 1]);
    run_fn(o->fini_fn);
}

/* RTLD_GLOBAL makes an object and its whole closure visible to every
 * later relocation. */
static void promote_global(struct object *root)
{
    struct object *q[MAX_OBJS];
    int head = 0, tail = 0;
    q[tail++] = root;
    while (head < tail) {
        struct object *o = q[head++];
        o->global = true;
        for (int k = 0; k < o->ndep; k++) {
            struct object *c = o->dep[k];
            bool seen = false;
            for (int m = 0; m < tail; m++)
                if (q[m] == c) {
                    seen = true;
                    break;
                }
            if (!seen && tail < MAX_OBJS) q[tail++] = c;
        }
    }
}

/* Carve a dlopen'ed module's TLS block out of the surplus.  Allocation is
 * top-down and nothing is ever given back: a block reserved by one
 * generation must not be handed to the next, because %fs offsets already
 * written into that module's code would then name someone else's bytes. */
static void tls_alloc(struct object *o)
{
    if (!o->tls_memsz) return;
    if (!g_tls_tp) fail("no TLS area for a dlopen'ed module", o->path);

    u64 a = o->tls_align ? o->tls_align : 1;
    u64 size = (o->tls_memsz + a - 1) & ~(a - 1);
    if (g_tls_cursor < g_tls_surplus_lo ||
        g_tls_cursor - g_tls_surplus_lo < size ||
        ((g_tls_cursor - size) & ~(a - 1)) < g_tls_surplus_lo)
        fail("TLS surplus exhausted", o->path);

    u64 off = (g_tls_cursor - size) & ~(a - 1);
    o->tls_id = (u64)(o - g_obj) + 1;
    o->tls_off = (i64)(off - g_tls_area);
    o->tls_tp_base = (i64)off - (i64)g_tls_tp;

    u8 *dst = (u8 *)off;
    const u8 *src = (const u8 *)(o->base + o->tls_vaddr);
    for (u64 k = 0; k < o->tls_filesz; k++) dst[k] = src[k];
    for (u64 k = o->tls_filesz; k < o->tls_memsz; k++) dst[k] = 0;
    ((struct lnxrm_tcb *)g_tls_tp)->module_base[o->tls_id] = o->tls_tp_base;
    g_tls_cursor = off;
}

/* Undo a dlopen that failed part-way.  Only objects and TLS blocks created
 * by THIS transaction are touched: edges, refcounts and symbols of already
 * loaded objects are committed only on success. */
static void txn_rollback(struct dl_txn *t)
{
    if (g_dl_fd >= 0) {
        kclose(g_dl_fd);
        g_dl_fd = -1;
    }
    for (int i = 0; i < t->nadded; i++) {
        struct object *o = t->added[i];
        for (int k = 0; k < o->nseg; k++)
            kmunmap((long)o->seg_lo[k], (long)(o->seg_hi[k] - o->seg_lo[k]));
        if (o->tls_id && g_tls_tp)
            ((struct lnxrm_tcb *)g_tls_tp)->module_base[o->tls_id] = 0;
        o->used = false;
        o->nseg = 0;
        o->ndep = 0;
        o->tls_id = 0;
        o->queued = false;
    }
    g_tls_cursor = t->tls_cursor;
    if (g_nobj > t->nobj_entry) g_nobj = t->nobj_entry;
}

static void unmap_object(struct object *o)
{
    if (o->tls_id && g_tls_tp)
        ((struct lnxrm_tcb *)g_tls_tp)->module_base[o->tls_id] = 0;
    for (int k = 0; k < o->nseg; k++)
        kmunmap((long)o->seg_lo[k], (long)(o->seg_hi[k] - o->seg_lo[k]));
    o->used = false;
    o->nseg = 0;
    o->ndep = 0;
    o->refcnt = 0;
    o->tls_id = 0;
    o->queued = false;
    o->inited = false;
}

/* Drop one explicit reference to `root`.  The reachable closure is walked
 * dependent-first, so a parent's edges are released before a child is
 * judged: a child stays while any surviving parent -- or an explicit
 * handle from elsewhere -- still counts it. */
static void release_tree(struct object *root)
{
    struct object *q[MAX_OBJS];
    int head = 0, tail = 0;
    q[tail++] = root;
    while (head < tail) {
        struct object *o = q[head++];
        for (int k = 0; k < o->ndep; k++) {
            struct object *c = o->dep[k];
            bool seen = false;
            for (int m = 0; m < tail; m++)
                if (q[m] == c) {
                    seen = true;
                    break;
                }
            if (!seen && tail < MAX_OBJS) q[tail++] = c;
        }
    }

    struct object *gone[MAX_OBJS];
    int ngone = 0;
    for (int i = 0; i < tail; i++) {
        struct object *o = q[i];
        if (o->permanent || o->nodelete) continue;
        if (o != root && o->refcnt > 0) continue;
        for (int k = 0; k < o->ndep; k++) o->dep[k]->refcnt--;
        gone[ngone++] = o;
    }
    for (int i = 0; i < ngone; i++) run_fini(gone[i]);
    for (int i = 0; i < ngone; i++) unmap_object(gone[i]);
}

static struct object *handle_object(void *handle)
{
    if (!handle) return 0;
    const struct dl_handle *h = (const struct dl_handle *)handle;
    if (h->magic != DL_HANDLE_MAGIC) return 0;
    u64 p = (u64)h->obj, lo = (u64)g_obj;
    if (p < lo || p >= lo + sizeof(g_obj) ||
        (p - lo) % sizeof(struct object))
        return 0;
    struct object *o = (struct object *)h->obj;
    if (!o->used || o->gen != h->gen) return 0;
    return o;
}

    /* Constructors run after the transaction commits: they are the loaded
     * program's own code, and a failure in one must not make ld.so unmap
 * objects the program already holds handles to.  Dependencies run before
 * dependents (reverse BFS). */
static void init_group(struct object *root)
{
    struct object *q[MAX_OBJS];
    int head = 0, tail = 0;
    q[tail++] = root;
    while (head < tail) {
        struct object *o = q[head++];
        for (int k = 0; k < o->ndep; k++) {
            struct object *c = o->dep[k];
            bool seen = false;
            for (int m = 0; m < tail; m++)
                if (q[m] == c) {
                    seen = true;
                    break;
                }
            if (!seen && tail < MAX_OBJS) q[tail++] = c;
        }
    }
    for (int i = tail - 1; i >= 0; i--) run_init(q[i]);
}

/* The whole load, separated from the setjmp frame on purpose: the body is
 * large and spills dozens of locals, and keeping all of that beside the
 * saved register set would make the setjmp wrapper hard to reason about.
 * A plain function boundary keeps the wrapper small and the transaction
 * state explicit.
 *
 * Returns the handle, or NULL when it took the "already loaded" path
 * (root_out stays NULL; no initializers have to run). */
__attribute__((noinline)) static void *dlopen_body(const char *path, int flags,
                                                  struct dl_txn *t,
                                                  struct object **root_out)
{
    *root_out = 0;

    char full[PATH_MAX];
    /* A bare soname resolves through the program's RUNPATH/RPATH and then
     * the loader's directory.  dlopen() has no caller frame to recover a
     * per-object search path from, so the program is the scope here. */
    if (!resolve_child(&g_obj[0], path, full, sizeof full))
        fail("cannot open", path);

    struct object *o = find_object(full);
    if (o) {
        /* Already loaded: another reference, no mapping and no init.
         * RTLD_NOLOAD's whole point is to answer this question. */
        if (flags & LNXRM_RTLD_NODELETE) o->nodelete = true;
        if (flags & LNXRM_RTLD_GLOBAL) promote_global(o);
        o->refcnt++;
        return &o->handle;
    }
    if (flags & LNXRM_RTLD_NOLOAD)
        fail("not loaded", full);

    o = map_object(full);
    o->group = o;
    load_closure(o); /* records every edge, maps every dependency */

    /* TLS before relocation: DTPMOD64/TPOFF64 encode ids and offsets. */
    for (int i = 0; i < t->nadded; i++) tls_alloc(t->added[i]);

    if (flags & LNXRM_RTLD_NODELETE) o->nodelete = true;
    if (flags & LNXRM_RTLD_GLOBAL) promote_global(o);

    /* Bind the whole group before any page is sealed: a relocation may
     * reach a symbol in a sibling that has not been relocated yet, and
     * sealing half a group would make a later failure unrecoverable. */
    for (int i = 0; i < t->nadded; i++) relocate(t->added[i]);
    for (int i = 0; i < t->nadded; i++) seal_relro(t->added[i]);

    /* Commit: the reference edges now exist, so a later dlclose can undo
     * them one by one. */
    for (int i = 0; i < t->nadded; i++)
        for (int k = 0; k < t->added[i]->ndep; k++)
            t->added[i]->dep[k]->refcnt++;
    o->refcnt++;

    *root_out = o;
    return &o->handle;
}

/* The failure branch returns through a call of its own: the value a
 * longjmp'ed frame produces must not be confused with the success path's
 * call result, and a separate function makes the NULL unambiguous. */
__attribute__((noinline)) static void *dlopen_abort(struct dl_txn *t)
{
    g_dl_jmp = t->prev;
    txn_rollback(t);
    g_txn_depth--;
    return 0;
}

static void *ldso_dlopen(const char *path, int flags)
{
    g_dl_err[0] = 0;

    if (!path) {
        /* dlopen(NULL): a handle for the global scope, as in POSIX. */
        return &g_obj[0].handle;
    }
    if (g_txn_depth == DL_MAX_TXN) {
        dl_err_set("dlopen nested too deep", 0);
        return 0;
    }

    struct dl_txn *t = &g_txn[g_txn_depth];
    t->prev = g_dl_jmp;
    t->nadded = 0;
    t->nobj_entry = g_nobj;
    t->tls_cursor = g_tls_cursor;
    g_txn_depth++;
    if (dl_setjmp(&t->jmp)) {
        /* fail() unwound here: undo every map and TLS block this call
         * made, report through dlerror(), and leave the process alive. */
        return dlopen_abort(t);
    }
    g_dl_jmp = &t->jmp;

    struct object *root = 0;
    void *handle = dlopen_body(path, flags, t, &root);

    g_dl_jmp = t->prev;
    g_txn_depth--;

    /* Constructors run after the transaction commits: they are the loaded
     * program's own code, and a failure in one must not make ld.so unmap
     * objects the program already holds handles to. */
    if (root) init_group(root);
    return handle;
}

/* A dlsym() handle names one object and its dependency closure; NULL (or
 * the dlopen(NULL) handle) names the global scope.  A TLS symbol's value
 * is its block offset, so the address the caller wants is TP + tp_base +
 * offset. */
static void *ldso_dlsym(void *handle, const char *name)
{
    if (!name) {
        dl_err_set("dlsym: null name", 0);
        return 0;
    }

    struct symbol_ref sr;
    bool found = false;
    struct object *o = handle_object(handle);
    if (handle && !o) {
        dl_err_set("invalid dlsym handle", name);
        return 0;
    }
    if (!o || o == &g_obj[0]) {
        for (int i = 0; i < g_nobj && !found; i++)
            if (g_obj[i].used && g_obj[i].global)
                found = object_lookup(&g_obj[i], name, 0, &sr);
    } else {
        found = closure_lookup(o, name, 0, &sr);
    }
    if (!found) {
        dl_err_set("undefined symbol", name);
        return 0;
    }
    if (sr.tls) {
        if (!g_tls_tp) return 0;
        return (void *)(g_tls_tp + (u64)sr.obj->tls_tp_base + sr.value);
    }
    return (void *)(sr.obj->base + sr.value);
}

static int ldso_dlclose(void *handle)
{
    struct object *o = handle_object(handle);
    if (!o) {
        dl_err_set("invalid dlclose handle", 0);
        return -1;
    }
    if (!o->refcnt) return 0;
    o->refcnt--;
    if (o->permanent || o == &g_obj[0]) return 0; /* startup objects live on */
    if (o->refcnt) return 0;
    if (o->nodelete) return 0; /* stays mapped, but its reference is gone */
    release_tree(o);
    return 0;
}

static const char *ldso_dlerror(void)
{
    return g_dl_err[0] ? g_dl_err : 0;
}

/* Fill the libulib-side vtable.  libulib.so is the program's copy of the
 * wrappers, and its __lnxrm_dl_api is a different object from the byte
 * inside ld.so, so the symbol is located by name after relocation rather
 * than referenced directly. */
static void publish_dl_api(void)
{
    struct symbol_ref sr;
    struct object *saved = g_scope_root;
    g_scope_root = &g_obj[0];
    bool found = lookup("__lnxrm_dl_api", 0, &sr);
    g_scope_root = saved;
    if (!found) return;

    struct lnxrm_dl_api *api =
        (struct lnxrm_dl_api *)(sr.obj->base + sr.value);
    api->open = ldso_dlopen;
    api->sym = ldso_dlsym;
    api->close = ldso_dlclose;
    api->error = ldso_dlerror;
}

/* ---- entry ------------------------------------------------------------- */

/* Runs with the kernel-built stack below us (see entry.S).  Returns the
 * program's entry point; entry.S restores the original stack pointer and
 * jumps to it, so the program reads argc from [rsp] exactly as execve
 * laid it out. */
long ldso_main(long argc, char **argv, char **envp, const u64 *auxv)
{
    (void)argc;
    (void)argv;
    (void)envp;

    /* The auxiliary vector is a (type, value) list ending at AT_NULL.
     * Six entries carry everything needed: where the program's header
     * table was mapped, how wide each entry is, how many there are, the
     * page size every segment is aligned to, where execution resumes once
     * the link is done, and where the kernel put this loader. */
    u64 phdr = 0, phent = 0, phnum = 0, pagesz = 0, entry = 0, base_self = 0;
    for (const u64 *a = auxv; a[0] != LNXRM_AT_NULL; a += 2) {
        switch (a[0]) {
        case LNXRM_AT_PHDR:  phdr = a[1]; break;
        case LNXRM_AT_PHENT: phent = a[1]; break;
        case LNXRM_AT_PHNUM: phnum = a[1]; break;
        case LNXRM_AT_PAGESZ: pagesz = a[1]; break;
        case LNXRM_AT_ENTRY: entry = a[1]; break;
        case LNXRM_AT_BASE:  base_self = a[1]; break;
        default: break;
        }
    }
    (void)base_self; /* see the header: this loader relocates nothing */
    if (!phdr || !phnum || !entry)
        fail("no usable auxiliary vector (need AT_PHDR/AT_PHNUM/AT_ENTRY)", 0);
    if (phent != sizeof(Elf64_Phdr)) fail("unexpected program header size", 0);
    /* Every segment below is placed and page-rounded with this loader's own
     * PAGE_SIZE, so a kernel that rounded differently would have to be told
     * rather than quietly produce misaligned mappings. */
    if (pagesz != PAGE_SIZE) fail("unsupported page size", 0);

    /* Object zero is the program: the kernel mapped it, but at a bias only
     * the kernel chose.  AT_PHDR is where the header table LANDS and
     * PT_PHDR.p_vaddr is where it is LINKED, so their difference is the
     * program's load bias -- the one number the program's own bytes cannot
     * yield, and the reason AT_PHDR exists.  Every address read out of the
     * program below is a link address and has to have this added. */
    const Elf64_Phdr *pph = (const Elf64_Phdr *)phdr;
    u64 pbias = 0;
    int have_phdr_seg = 0;
    for (u64 i = 0; i < phnum; i++)
        if (pph[i].p_type == PT_PHDR) {
            if (phdr < pph[i].p_vaddr) fail("program header table below its link address", 0);
            pbias = phdr - pph[i].p_vaddr;
            have_phdr_seg = 1;
            break;
        }
    if (!have_phdr_seg)
        fail("program has no PT_PHDR (cannot recover its load bias)", 0);

    struct object *prog = &g_obj[g_nobj++];
    copy_path(prog->path, sizeof prog->path, "(program)");
    prog->base = pbias;
    prog->dyn = 0;
    prog->syms = 0;
    prog->strtab = 0;
    prog->strsz = 0;
    prog->nsyms = 0;
    prog->rela = 0;
    prog->nrela = 0;
    prog->plt = 0;
    prog->nplt = 0;
    prog->relro_vaddr = 0;
    prog->relro_size = 0;
    prog->nneeded = 0;
    prog->queued = false;
    prog->used = true;
    prog->gen = 1;
    prog->handle.magic = DL_HANDLE_MAGIC;
    prog->handle.gen = prog->gen;
    prog->handle.obj = prog;
    prog->group = prog;
    prog->inited = false; /* ld.so runs the startup constructors below */

    find_relro(prog, pph, (int)phnum);
    find_tls(prog, pph, (int)phnum);

    for (u64 i = 0; i < phnum; i++)
        if (pph[i].p_type == PT_DYNAMIC) {
            prog->dyn = (const Elf64_Dyn *)(pbias + pph[i].p_vaddr);
            break;
        }
    if (!prog->dyn) fail("program has no PT_DYNAMIC", 0);

    parse_dynamic(prog);
    load_closure(prog); /* maps the whole DT_NEEDED graph, program first */

    /* The startup graph is the global scope and is permanent: dlopen()
     * of one of these only adds a reference, dlclose() never unmaps it.
     * Constructors are run below, after every relocation and after the
     * dlopen vtable exists, so a constructor may itself dlopen(). */
    prog->permanent = true;
    prog->global = true;
    for (int i = 1; i < g_nobj; i++) {
        g_obj[i].permanent = true;
        g_obj[i].global = true;
    }

    setup_tls(); /* layout before relocations that encode TLS offsets */

    /* Eager binding: everything is resolved before the program runs, so no
     * relocation can be reached half-applied. */
    for (int i = 0; i < g_nobj; i++) relocate(&g_obj[i]);

    /* ...and only now may the GOT/PLT pages the linker promised are never
     * written again become read-only.  Sealing before the last relocation
     * would fault in the loader itself. */
    for (int i = 0; i < g_nobj; i++) seal_relro(&g_obj[i]);

    /* libulib's dlopen/dlsym/dlclose wrappers call through this vtable;
     * it has to exist before any constructor (or the program) runs. */
    publish_dl_api();

    /* Startup constructors: dependencies before dependents, DT_INIT before
     * DT_INIT_ARRAY, exactly the dlopen order.  Running the program's own
     * initializers here is deliberate: crt0 goes straight to main(). */
    init_group(prog);

    return (long)entry;
}
