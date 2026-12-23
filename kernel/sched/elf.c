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

#include <elf.h>
#include <mm/mm.h>
#include <console.h>

static const Elf64_Phdr *phdr_table(const void *img, size_t imgsize, int *count)
{
    if (!img || imgsize < sizeof(Elf64_Ehdr)) return NULL;
    const Elf64_Ehdr *eh = img;
    if (memcmp(eh->e_ident,
               "\x7f"
               "ELF",
               4) ||
        eh->e_ident[4] != 2)
        return NULL;
    if (eh->e_phoff > imgsize || eh->e_phnum > 128 ||
        (u64)eh->e_phnum * sizeof(Elf64_Phdr) > imgsize - eh->e_phoff)
        return NULL;
    *count = eh->e_phnum;
    return (const Elf64_Phdr *)((const u8 *)img + eh->e_phoff);
}

static const Elf64_Ehdr *elf_header(const void *img, size_t imgsize)
{
    if (!img || imgsize < sizeof(Elf64_Ehdr)) return NULL;
    const Elf64_Ehdr *eh = img;
    if (memcmp(eh->e_ident,
               "\x7f"
               "ELF",
               4) ||
        eh->e_ident[4] != 2) {
        kprintf("[elf] not an ELF64 image\n");
        return NULL;
    }
    return eh;
}

static u64 load_at(u64 pml4, const void *img, size_t imgsize, u64 bias, u64 *brk_end)
{
    const Elf64_Ehdr *eh = elf_header(img, imgsize);
    if (!eh) return 0; /* NULL is not an image */

    if (bias + eh->e_entry < bias) { /* the addition wrapped */
        kprintf("[elf] e_entry %#lx wraps past the load bias\n", (u64)eh->e_entry);
        return 0;
    }
    u64 entry = bias + eh->e_entry;
    if (entry < USER_BASE || entry >= USER_MAX_VMA) {
        kprintf("[elf] e_entry %#lx outside user space\n", entry);
        return 0;
    }

    u64 max_end = 0;
    int phnum = 0;
    const Elf64_Phdr *ph = phdr_table(img, imgsize, &phnum);
    if (!ph) {
        kprintf("[elf] malformed program header table\n");
        return 0;
    }
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (bias + ph[i].p_vaddr < bias) continue;
        u64 vaddr = bias + ph[i].p_vaddr;
        if (vaddr + ph[i].p_memsz <= vaddr || vaddr < USER_BASE || vaddr >= USER_MAX_VMA)
            continue;
        if (ph[i].p_offset > imgsize || ph[i].p_filesz > imgsize - ph[i].p_offset ||
            ph[i].p_filesz > ph[i].p_memsz) {
            kprintf("[elf] malformed segment %d (off=%#lx filesz=%#lx "
                    "imgsize=%#lx)\n",
                    i, (u64)ph[i].p_offset, (u64)ph[i].p_filesz, (u64)imgsize);
            return 0;
        }
        u64 va = ALIGN_DOWN(vaddr, PAGE_SIZE);
        u64 end = ALIGN_UP(vaddr + ph[i].p_memsz, PAGE_SIZE);

        for (u64 page = va; page < end; page += PAGE_SIZE) {
            bool w = !!(ph[i].p_flags & PF_W);
            bool x = !!(ph[i].p_flags & PF_X);
            u64 pa = 0;
            if (!vmm_translate_in(pml4, page)) {
                pa = pmm_alloc();
                if (!pa) return 0;
                memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
            }
            if (vmm_map_user(pml4, page, pa, w, true, x) < 0) {
                if (pa) pmm_free(pa);
                return 0; /* no room for the page tables: load failed */
            }
        }

        {
            u64 done = 0;
            while (done < ph[i].p_filesz) {
                u64 va_cur = vaddr + done;
                u64 pa = vmm_translate_in(pml4, va_cur);
                if (!pa) return 0; /* the loop above mapped every page */
                size_t chunk = PAGE_SIZE - (va_cur & (PAGE_SIZE - 1));
                if (chunk > ph[i].p_filesz - done) chunk = ph[i].p_filesz - done;
                memcpy((void *)PHYS_TO_VIRT(pa), (const u8 *)img + ph[i].p_offset + done,
                       chunk);
                done += chunk;
            }
        }

        if (end > max_end) max_end = end;
    }
    *brk_end = ALIGN_UP(max_end, PAGE_SIZE);
    return entry;
}

u64 elf_load(u64 pml4, const void *img, size_t imgsize, u64 *brk_end)
{
    const Elf64_Ehdr *eh = elf_header(img, imgsize);
    if (!eh) return 0;
    if (eh->e_type != ET_EXEC) { /* ET_DYN needs a bias: elf_load_dyn() */
        kprintf("[elf] e_type %d unsupported (need ET_EXEC)\n", eh->e_type);
        return 0;
    }
    return load_at(pml4, img, imgsize, 0, brk_end);
}

u64 elf_load_dyn(u64 pml4, const void *img, size_t imgsize, u64 bias, u64 *brk_end)
{
    const Elf64_Ehdr *eh = elf_header(img, imgsize);
    if (!eh) return 0;
    if (eh->e_type != ET_DYN) { /* ET_EXEC is linked absolutely: no bias to give */
        kprintf("[elf] e_type %d unsupported (need ET_DYN)\n", eh->e_type);
        return 0;
    }
    if (!bias) {
        kprintf("[elf] ET_DYN image loaded with no bias\n");
        return 0;
    }
    return load_at(pml4, img, imgsize, bias, brk_end);
}

int elf_place(const void *img, size_t imgsize, u64 *cursor, u64 *bias, u64 *lo, u64 *hi)
{
    if (!cursor || !bias || !lo || !hi) return -1;
    if (*cursor < USER_BASE || *cursor >= USER_MAX_VMA) return -1;

    const Elf64_Ehdr *eh = elf_header(img, imgsize);
    if (!eh) return -1;
    if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
        kprintf("[elf] e_type %d cannot be placed\n", eh->e_type);
        return -1;
    }

    u64 slo = 0, shi = 0;
    if (elf_image_range(img, imgsize, &slo, &shi) < 0) {
        kprintf("[elf] image has no loadable segment\n");
        return -1;
    }

    if (eh->e_type == ET_EXEC) {
        *bias = 0;
        if (shi > *cursor) *cursor = shi;
    } else {
        if (shi > USER_MAX_VMA - *cursor) {
            kprintf("[elf] image of %#lx bytes does not fit in user space\n", shi);
            return -1;
        }
        *bias = *cursor;
        *cursor += shi;
    }
    *lo = slo;
    *hi = shi;
    return eh->e_type;
}

int elf_interp_path(const void *img, size_t imgsize, char *out, size_t outsz)
{
    if (!out || !outsz) return -1;
    int phnum = 0;
    const Elf64_Phdr *ph = phdr_table(img, imgsize, &phnum);
    if (!ph) return -1;

    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_INTERP) continue;
        if (ph[i].p_offset > imgsize || ph[i].p_filesz > imgsize - ph[i].p_offset)
            return -1;
        if (ph[i].p_filesz >= outsz) return -1;
        memcpy(out, (const u8 *)img + ph[i].p_offset, ph[i].p_filesz);
        out[ph[i].p_filesz] = 0; /* in bounds: p_filesz < outsz */
        return 1;
    }
    return 0; /* no PT_INTERP: a static image */
}

int elf_get_phdrs(const void *img, size_t imgsize, struct elf_phdrs *out)
{
    if (!out) return -1;
    out->vaddr = out->entsize = out->count = 0;

    int phnum = 0;
    const Elf64_Phdr *ph = phdr_table(img, imgsize, &phnum);
    if (!ph) return -1;
    const Elf64_Ehdr *eh = img;
    out->entsize = eh->e_phentsize;
    out->count = (u64)phnum;

    bool dyn = eh->e_type == ET_DYN;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (dyn ? ph[i].p_vaddr >= USER_MAX_VMA
                : (ph[i].p_vaddr < USER_BASE || ph[i].p_vaddr >= USER_MAX_VMA))
            continue;
        if (ph[i].p_offset > eh->e_phoff) continue;
        u64 delta = eh->e_phoff - ph[i].p_offset;
        if (delta >= ph[i].p_filesz) continue;
        if (ph[i].p_vaddr + delta < ph[i].p_vaddr) continue; /* wraps */
        out->vaddr = ph[i].p_vaddr + delta;
        return 0;
    }
    return 0; /* well-formed image, just no mapped header table */
}

int elf_image_range(const void *img, size_t imgsize, u64 *lo, u64 *hi)
{
    if (!lo || !hi) return -1;
    int phnum = 0;
    const Elf64_Phdr *ph = phdr_table(img, imgsize, &phnum);
    if (!ph) return -1;
    const Elf64_Ehdr *eh = img;

    bool dyn = eh->e_type == ET_DYN;
    u64 low = 0, high = 0;
    int seen = 0;
    for (int i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_vaddr + ph[i].p_memsz <= ph[i].p_vaddr) continue;
        if (dyn ? ph[i].p_vaddr >= USER_MAX_VMA
                : (ph[i].p_vaddr < USER_BASE || ph[i].p_vaddr >= USER_MAX_VMA))
            continue;

        u64 s = ALIGN_DOWN(ph[i].p_vaddr, PAGE_SIZE);
        u64 e = ALIGN_UP(ph[i].p_vaddr + ph[i].p_memsz, PAGE_SIZE);
        if (!seen || s < low) low = s;
        if (!seen || e > high) high = e;
        seen = 1;
    }
    if (!seen) return -1; /* nothing loadable: no span to compare */
    *lo = low;
    *hi = high;
    return 0;
}
