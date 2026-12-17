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

#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ELF64 (usr/include flavor kept minimal) */
typedef struct {
    u8 e_ident[16];
    u16 e_type, e_machine;
    u32 e_version;
    u64 e_entry;
    u64 e_phoff;
    u64 e_shoff;
    u32 e_flags;
    u16 e_ehsize, e_phentsize, e_phnum;
    u16 e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    u32 p_type;
    u32 p_flags;
    u64 p_offset;
    u64 p_vaddr;
    u64 p_paddr;
    u64 p_filesz;
    u64 p_memsz;
    u64 p_align;
} Elf64_Phdr;

#define PT_LOAD    1
#define PT_DYNAMIC 2 /* where the dynamic linking metadata lives */
#define PT_INTERP  3 /* path of the program's interpreter (the ldso) */
#define PT_PHDR    6 /* the program header table itself, if mapped */
#define PT_TLS     7 /* thread-local storage template (variant II) */
#define PT_GNU_RELRO 0x6474e552 /* pages dead after relocation: seal them */
#define PF_X       1 /* segment may be executed: mapped without PG_NX */
#define PF_W       2
#define PF_R       4

/* e_type values this loader accepts.  ET_EXEC is linked at absolute
 * addresses and is mapped where it says; ET_DYN is linked at 0 and is
 * mapped at a load bias the kernel picks (elf_place).  Everything else --
 * ET_REL, ET_CORE, a value nobody assigned -- is not an image to run. */
#define ET_EXEC 2
#define ET_DYN  3

/* ---- dynamic linking ------------------------------------------------ *
 * The kernel reads PT_INTERP and nothing else from this half: everything
 * below exists for userland's loader (userland/ldso), which walks the
 * dynamic section, loads DT_NEEDED objects and applies relocations.  It
 * shares this header so the two cannot drift apart on structure layout --
 * a wrong Elf64_Dym size would be a silent stack-smash in ldso, not a
 * compile error.                                              */

typedef struct {
    u64 d_tag; /* DT_* below */
    union {
        u64 d_val;
        u64 d_ptr; /* interpreted as a virtual address, load bias included */
    } d_un;
} Elf64_Dyn;

typedef struct {
    u32 st_name;  /* offset into .dynstr */
    u8 st_info;   /* binding << 4 | type */
    u8 st_other;  /* visibility */
    u16 st_shndx; /* SHN_UNDEF when the definition lives elsewhere */
    u64 st_value;
    u64 st_size;
} Elf64_Sym;

typedef struct {
    u64 r_offset; /* where to write the answer (a virtual address) */
    u64 r_info;   /* symbol index << 32 | relocation type */
    i64 r_addend;
} Elf64_Rela;

/* Dynamic section tags.  Only the ones a loader actually consumes; the
 * numbering is the ELF spec's, not ours. */
#define DT_NULL     0
#define DT_NEEDED   1  /* a shared object this one depends on */
#define DT_PLTRELSZ 2  /* bytes of .rela.plt */
#define DT_PLTGOT   3  /* address of the GOT's PLT part */
#define DT_HASH     4  /* sysv hash: gives a countable symbol table */
#define DT_STRTAB   5
#define DT_SYMTAB   6
#define DT_RELA     7  /* .rela.dyn */
#define DT_RELASZ   8
#define DT_RELAENT  9  /* must be sizeof(Elf64_Rela) */
#define DT_STRSZ    10
#define DT_SYMENT   11 /* must be sizeof(Elf64_Sym) */
#define DT_PLTREL   20 /* DT_RELA or DT_REL, as a DT_* tag */
#define DT_JMPREL   23 /* .rela.plt */
#define DT_BIND_NOW 24 /* presence alone asks for eager binding */
#define DT_INIT     12 /* one function to run after relocation */
#define DT_FINI     13 /* one function to run before unloading */
#define DT_SONAME   14 /* dynstr offset of the shared object's name */
#define DT_RPATH    15 /* dynstr offset of a colon-separated search path */
#define DT_RUNPATH  29 /* like DT_RPATH, but only for direct dependencies */
#define DT_INIT_ARRAY   25
#define DT_FINI_ARRAY   26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_FLAGS    30 /* DF_* below */
#define DT_GNU_HASH 0x6ffffef5 /* lld's default; not usable for a count */
#define DT_FLAGS_1  0x6ffffffb /* DF_1_* below */

#define DF_BIND_NOW 0x8 /* DT_FLAGS: resolve every PLT slot at load */
#define DF_1_NOW    0x1 /* DT_FLAGS_1: the same request, newer tag */

/* x86-64 relocation types this loader applies.  RELATIVE carries no
 * symbol: it is `*where += load_bias`, which is how an ET_DYN object fixes
 * up its own internal pointers.  GLOB_DAT/JUMP_SLOT look a name up in the
 * global scope -- GOT slots and PLT slots respectively. */
#define R_X86_64_64       1
#define R_X86_64_COPY     5
#define R_X86_64_GLOB_DAT 6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE 8
#define R_X86_64_DTPMOD64 16 /* module id of a general-dynamic TLS symbol */
#define R_X86_64_DTPOFF64 17 /* symbol offset inside its TLS block */
#define R_X86_64_TPOFF64  18 /* symbol offset relative to the thread pointer */
#define R_X86_64_TLSGD    19 /* resolved by the static linker, never here */
#define R_X86_64_TLSLD    20
#define R_X86_64_DTPOFF32 21
#define R_X86_64_GOTTPOFF 22 /* initial-exec GOT slot: TP-relative offset */
#define R_X86_64_TPOFF32  23
#define R_X86_64_GOTPC32_TLSDESC 34
#define R_X86_64_TLSDESC_CALL    35
#define R_X86_64_TLSDESC         36

#define ELF64_R_SYM(i)  ((u32)((i) >> 32))
#define ELF64_R_TYPE(i) ((u32)(i))
#define ELF64_ST_BIND(i) ((i) >> 4)
#define ELF64_ST_TYPE(i) ((i) & 0xf)
#define ELF64_ST_VISIBILITY(i) ((i) & 0x3)

#define STB_LOCAL  0
#define STB_GLOBAL 1
#define STB_WEAK   2
#define STT_NOTYPE 0
#define STT_OBJECT 1
#define STT_FUNC   2
#define STT_TLS    6 /* st_value is an offset inside the module's TLS block */
#define STV_DEFAULT  0
#define STV_INTERNAL 1
#define STV_HIDDEN   2
#define STV_PROTECTED 3
#define SHN_UNDEF  0

/* sysv hash header sitting at DT_HASH: nbucket, nchain, buckets[],
 * chains[].  nchain IS the symbol count, which is what makes a linear
 * name scan possible at all when the object carries no GNU hash. */
typedef struct {
    u32 nbucket;
    u32 nchain;
    /* u32 bucket[nbucket]; u32 chain[nchain]; -- flexible tail */
} Elf64_Hash;

/* GNU hash (DT_GNU_HASH): the header is followed by bloom[bloom_size]
 * 64-bit words, bucket[nbuckets] and a chain[] whose length must be walked
 * (there is no stored symbol count). */
typedef struct {
    u32 nbuckets;
    u32 symoffset;  /* first symbol index covered by bucket/chain */
    u32 bloom_size; /* number of 64-bit bloom words */
    u32 bloom_shift;
    /* u64 bloom[bloom_size]; u32 bucket[nbuckets]; u32 chain[]; */
} Elf64_GnuHash;

/* Symbol versioning (DT_VERSYM + DT_VERDEF/DT_VERNEED).  Offsets inside a
 * Verdef/Verneed are relative to THAT structure, not to the table start --
 * the walkers add them to the current entry, not to the base. */
typedef struct {
    u16 vd_version;
    u16 vd_flags;
    u16 vd_ndx;  /* index this definition answers to in .gnu.version */
    u16 vd_cnt;
    u32 vd_hash;
    u32 vd_aux;  /* offset (from this Verdef) to the first Verdaux */
    u32 vd_next; /* offset (from this Verdef) to the next one, 0 = last */
} Elf64_Verdef;

typedef struct {
    u32 vda_name; /* dynstr offset of the version name */
    u32 vda_next;
} Elf64_Verdaux;

typedef struct {
    u16 vn_version;
    u16 vn_cnt;
    u32 vn_file; /* dynstr offset of the provider's soname (unused here) */
    u32 vn_aux;  /* offset (from this Verneed) to the first Vernaux */
    u32 vn_next;
} Elf64_Verneed;

typedef struct {
    u32 vna_hash;
    u16 vna_flags;
    u16 vna_other; /* index this need answers to in .gnu.version */
    u32 vna_name;  /* dynstr offset of the version name */
    u32 vna_next;
} Elf64_Vernaux;

#define DT_VERSYM    0x6ffffff0
#define DT_VERDEF    0x6ffffffc
#define DT_VERDEFNUM 0x6ffffffd
#define DT_VERNEED   0x6ffffffe
#define DT_VERNEEDNUM 0x6fffffff

#define VERSYM_HIDDEN  0x8000 /* definition is not the default version */
#define VERSYM_VERSION 0x7fff
#define VER_FLG_BASE   0x1 /* the Verdef naming the object itself */
#define VER_FLG_WEAK   0x2

/* kernel/sched/elf.c -- load an ET_EXEC image into address space `pml4`
 * at the addresses it is linked at (load bias 0).  Returns the entry point
 * or 0 on failure; sets *brk_end to the first free byte.  ET_DYN images
 * are refused here -- they need a bias, which is elf_load_dyn()'s job. */
u64 elf_load(u64 pml4, const void *img, size_t imgsize, u64 *brk_end);

/* Load an ET_DYN image into `pml4` at load bias `bias`: segment p_vaddr
 * lands at bias + p_vaddr, and the returned entry point has the bias
 * applied.  `bias` comes from elf_place(); an ET_EXEC image is refused
 * (it cannot be relocated) and so is a bias that would push any part of
 * the image outside user space.  Returns 0 on failure; *brk_end is only
 * written on success. */
u64 elf_load_dyn(u64 pml4, const void *img, size_t imgsize, u64 bias, u64 *brk_end);

/* Where `img` will be loaded, so two images can be proved disjoint before
 * either is mapped.  `*cursor` is the first user address not yet claimed;
 * on success it is advanced past this image.  Returns the image's ELF type
 * (ET_EXEC or ET_DYN, which is also which loader to call), and fills *bias
 * with the load bias, plus `lo` and `hi` with the span in LINK addresses --
 * add *bias to either end for the span as it will be mapped (for ET_EXEC the
 * bias is 0, so they already are).  Returns -1 for an image that is not a
 * loadable ELF64, that has no PT_LOAD, or that cannot be placed at *cursor. */
int elf_place(const void *img, size_t imgsize, u64 *cursor, u64 *bias, u64 *lo,
              u64 *hi);

/* Path of PT_INTERP, NUL-terminated into `out` (capacity `outsz`).
 * Returns 1 when the image names an interpreter, 0 for a static image,
 * and -1 when the segment is malformed (truncated, absurdly long): the
 * caller must turn -1 into ENOEXEC rather than silently running the
 * program without the loader it asked for.  `img` is the whole file, so
 * the path is read straight out of it. */
int elf_interp_path(const void *img, size_t imgsize, char *out, size_t outsz);

/* Program-header facts execve publishes in the auxiliary vector.  `vaddr`
 * is the table's virtual address in the image's OWN address space: add the
 * load bias from elf_place() to get AT_PHDR (an ET_EXEC image has bias 0,
 * so for it `vaddr` already is the answer).  It is 0 when no PT_LOAD covers
 * the table -- a `-Ttext` link can put the ELF header below USER_BASE,
 * where elf_load skips it, and a program built that way simply has no
 * AT_PHDR to offer.  Returns 0, or -1 when `img` is not a usable ELF64. */
struct elf_phdrs {
    u64 vaddr;    /* table address in link space; + bias = AT_PHDR */
    u64 entsize;  /* AT_PHENT */
    u64 count;    /* AT_PHNUM */
};
int elf_get_phdrs(const void *img, size_t imgsize, struct elf_phdrs *out);

/* Memory span the image's PT_LOAD segments occupy, in LINK addresses:
 * [*lo, *hi), page aligned, or -1 when it has none.  Add the load bias
 * from elf_place() for the span as mapped (ET_EXEC has bias 0).
 * execve loads a program and its interpreter into ONE address space, and
 * elf_load() reuses a page that is already mapped instead of failing --
 * so two images whose spans overlap would have their bytes silently merged
 * rather than one of them refused.  This is what proves they cannot: a
 * segment is counted when SOME legal bias could map it, so the answer can
 * only ever over-estimate, never certify a real collision as safe. */
int elf_image_range(const void *img, size_t imgsize, u64 *lo, u64 *hi);

#ifdef __cplusplus
}
#endif
