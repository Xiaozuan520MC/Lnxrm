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

#include <mm/pagecache.h>
#include <mm/mm.h>
#include <mm/vma.h>
#include <sys/sched.h> /* mm_struct: the i_mmap collector pins the mm */
#include <sys/vfs.h>
#include <sys/spinlock.h>
#include <console.h>

#define AS_BUCKETS 64   /* power of two: the hash masks instead of dividing */
#define PC_BUCKETS 32   /* per-address_space page buckets */

struct pc_page {
    u64 index; /* page offset in the file */
    u64 pa;    /* frame holding it */
    struct pc_page *next;
};

struct address_space {
    u64 dev, ino;
    u32 nr_pages;
    u32 refs;
    struct vma *i_mmap; /* mappings of this object (kernel/mm/rmap.c) */
    struct pc_page *pages[PC_BUCKETS];
    struct address_space *next;
};

static struct address_space *as_tab[AS_BUCKETS];
static spinlock_t pc_lock = SPINLOCK_INIT;
static u64 pc_nr_pages; /* entries across every address_space */

/* Identity + offset mixed only enough to spread neighbouring offsets */
static u32 as_hash(u64 dev, u64 ino)
{
    u64 h = dev * 0x9E3779B97F4A7C15ULL ^ (ino << 12);
    h ^= h >> 29;
    return (u32)(h & (AS_BUCKETS - 1));
}

static u32 pc_hash(u64 index)
{
    u64 h = index * 0x9E3779B97F4A7C15ULL;
    h ^= h >> 32;
    return (u32)(h & (PC_BUCKETS - 1));
}

static struct vnode *file_inode(struct file *f)
{
    if (!vfs_file_is_regular(f) || !f->priv) return NULL;
    return (struct vnode *)f->priv;
}

static void pc_key(const struct vnode *vn, u64 *dev, u64 *ino)
{
    if (vn->ino) {
        *dev = vn->dev;
        *ino = vn->ino;
    } else {
        *dev = (u64)(uptr)vn;
        *ino = 0;
    }
}

/* Caller holds pc_lock. */
static struct address_space *as_find_locked(u64 dev, u64 ino)
{
    for (struct address_space *as = as_tab[as_hash(dev, ino)]; as; as = as->next)
        if (as->dev == dev && as->ino == ino) return as;
    return NULL;
}

/* Caller holds pc_lock.  NULL when the bookkeeping node cannot be had. */
static struct address_space *as_get_locked(u64 dev, u64 ino)
{
    struct address_space *as = as_find_locked(dev, ino);
    if (as) return as;
    as = kmalloc(sizeof(*as));
    if (!as) return NULL;
    memset(as, 0, sizeof(*as));
    as->dev = dev;
    as->ino = ino;
    as->next = as_tab[as_hash(dev, ino)];
    as_tab[as_hash(dev, ino)] = as;
    return as;
}

static void as_bind_locked(struct address_space *as, struct vnode *vn)
{
    if (vn->pc_as != as) {
        vn->pc_as = as;
        as->refs++;
    }
}

/* Caller holds pc_lock. */
static struct pc_page *pc_find_locked(struct address_space *as, u64 index)
{
    for (struct pc_page *e = as->pages[pc_hash(index)]; e; e = e->next)
        if (e->index == index) return e;
    return NULL;
}

static void pc_publish_locked(struct address_space *as, u64 index, u64 pa,
                              struct pc_page *e)
{
    e->index = index;
    e->pa = pa;
    e->next = as->pages[pc_hash(index)];
    as->pages[pc_hash(index)] = e;
    as->nr_pages++;
    __atomic_add_fetch(&pc_nr_pages, 1, __ATOMIC_RELAXED);

    struct page *p = pmm_page(pa);
    if (p) {
        p->mapping = as;
        p->index = index;
        p->flags &= ~(PG_dirty | PG_writeback);
    }
    lru_add(pa, false);   /* the page is now a file page: on the file LRU */
    pmm_ref(pa);          /* the allocator's seed becomes the cache's */
}

u64 pagecache_get(struct file *f, u64 off)
{
    struct vnode *vn = file_inode(f);
    if (!vn) return 0;
    off &= ~(u64)(PAGE_SIZE - 1);
    u64 kdev, kino;
    pc_key(vn, &kdev, &kino);

    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    struct address_space *as = as_get_locked(kdev, kino);
    u64 pa = 0;
    if (as) {
        as_bind_locked(as, vn); /* the node remembers its object: unlink may change ino */
        struct pc_page *e = pc_find_locked(as, off >> 12);
        if (e) {
            pa = e->pa;
            pmm_ref(pa); /* the caller's mapping reference */
        }
    }
    spin_unlock_irqrestore(&pc_lock, flags);
    if (pa) return pa;

    u64 npa = pmm_alloc();
    if (!npa) return 0;
    memset((void *)PHYS_TO_VIRT(npa), 0, PAGE_SIZE);
    long r = vfs_pread(f, (void *)PHYS_TO_VIRT(npa), PAGE_SIZE, off);
    if (r < 0) {
        pmm_free(npa);
        return 0;
    }

    struct pc_page *ne = kmalloc(sizeof(*ne));
    if (!ne) {
        pmm_free(npa);
        return 0;
    }

    spin_lock_irqsave(&pc_lock, &flags);
    as = as_get_locked(kdev, kino);
    if (!as) {
        spin_unlock_irqrestore(&pc_lock, flags);
        kfree(ne);
        pmm_free(npa);
        return 0;
    }
    as_bind_locked(as, vn);
    struct pc_page *e = pc_find_locked(as, off >> 12);
    if (e) {
        pa = e->pa;
        pmm_ref(pa);
        spin_unlock_irqrestore(&pc_lock, flags);
        kfree(ne);
        pmm_free(npa);
        return pa;
    }
    pc_publish_locked(as, off >> 12, npa, ne);
    spin_unlock_irqrestore(&pc_lock, flags);
    return npa;
}

void pagecache_update(struct file *f, const void *buf, size_t n, u64 off)
{
    struct vnode *vn = file_inode(f);
    if (!vn || !n) return;
    const u8 *src = buf;
    u64 kdev, kino;
    pc_key(vn, &kdev, &kino);

    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    struct address_space *as = as_find_locked(kdev, kino);
    while (as && n) {
        u64 index = off >> 12;
        u64 delta = off & (PAGE_SIZE - 1);
        size_t chunk = PAGE_SIZE - delta;
        if (chunk > n) chunk = n;
        struct pc_page *e = pc_find_locked(as, index);
        if (e) memcpy((void *)(PHYS_TO_VIRT(e->pa) + delta), src, chunk);
        src += chunk;
        off += chunk;
        n -= chunk;
    }
    spin_unlock_irqrestore(&pc_lock, flags);
}

void pagecache_mark_dirty(u64 pa)
{
    struct page *p = pmm_page(pa);
    if (p) __atomic_fetch_or(&p->flags, PG_dirty, __ATOMIC_RELAXED);
}

void pagecache_clear_dirty(u64 pa)
{
    struct page *p = pmm_page(pa);
    if (p) __atomic_fetch_and(&p->flags, ~PG_dirty, __ATOMIC_RELAXED);
}

static u64 pc_unlink_locked(struct address_space *as, struct pc_page **pp)
{
    struct pc_page *e = *pp;
    *pp = e->next;
    as->nr_pages--;
    __atomic_fetch_sub(&pc_nr_pages, 1, __ATOMIC_RELAXED);
    u64 pa = e->pa;
    kfree(e);
    struct page *p = pmm_page(pa);
    if (p) {
        p->mapping = NULL;
        p->index = 0;
    }
    return pa;
}

/* Caller holds pc_lock. */
static struct pc_page **pc_slot_locked(struct address_space *as, u64 index)
{
    struct pc_page **pp = &as->pages[pc_hash(index)];
    while (*pp && (*pp)->index != index) pp = &(*pp)->next;
    return pp;
}

u32 pagecache_evict(u64 pa)
{
    struct page *p = pmm_page(pa);
    if (!p || !p->mapping) return 0;
    struct address_space *want = (struct address_space *)p->mapping;
    u64 index = p->index;

    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    if (p->mapping != want || p->index != index ||
        (p->flags & (PG_dirty | PG_writeback)) ||
        __atomic_load_n(&p->refcount, __ATOMIC_RELAXED) != 1) {
        spin_unlock_irqrestore(&pc_lock, flags);
        return 0;
    }
    struct pc_page **pp = pc_slot_locked(want, index);
    if (!*pp) {
        spin_unlock_irqrestore(&pc_lock, flags);
        return 0;
    }
    pc_unlink_locked(want, pp);
    spin_unlock_irqrestore(&pc_lock, flags);
    lru_del(pa);   /* after pc_lock: the two leaf locks never nest */
    pmm_free(pa);  /* the cache's reference */
    return 1;
}

u32 pagecache_reclaim(u32 nr)
{
    return lru_reclaim(nr);
}

u64 pagecache_pages(void)
{ return __atomic_load_n(&pc_nr_pages, __ATOMIC_RELAXED); }

/* ---- i_mmap list (the reverse map's file half) */
struct vma *pagecache_i_mmap(struct address_space *as)
{ return as ? as->i_mmap : NULL; }

void pagecache_i_mmap_add(struct address_space *as, struct vma *v)
{
    if (!as || !v || v->as) return;
    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    v->as = as;
    v->as_next = as->i_mmap;
    as->i_mmap = v;
    spin_unlock_irqrestore(&pc_lock, flags);
}

u32 pagecache_i_mmap_collect(struct address_space *as, struct vma **out, u32 max)
{
    u32 n = 0;
    if (!as || !out || !max) return 0;
    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    for (struct vma *v = as->i_mmap; v && n < max; v = v->as_next) {
        if (v->mm) __sync_fetch_and_add(&v->mm->refcnt, 1); /* pin for the caller */
        out[n++] = v;
    }
    spin_unlock_irqrestore(&pc_lock, flags);
    return n;
}

void pagecache_i_mmap_del(struct vma *v)
{    if (!v || !v->as) return;
    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    struct vma **pp = &v->as->i_mmap;
    while (*pp && *pp != v) pp = &(*pp)->as_next;
    if (*pp == v) *pp = v->as_next;
    v->as = NULL;
    v->as_next = NULL;
    spin_unlock_irqrestore(&pc_lock, flags);
}

void pagecache_drop_file(struct file *f)
{
    struct vnode *vn = file_inode(f);
    if (!vn) return;

    u64 flags;
    spin_lock_irqsave(&pc_lock, &flags);
    struct address_space *as = (struct address_space *)vn->pc_as;
    vn->pc_as = NULL;
    if (!as) {
        spin_unlock_irqrestore(&pc_lock, flags);
        return;
    }
    if (as->refs > 1) {
        as->refs--;
        spin_unlock_irqrestore(&pc_lock, flags);
        return;
    }
    as->refs = 0;
    struct address_space **app = &as_tab[as_hash(as->dev, as->ino)];
    while (*app && *app != as) app = &(*app)->next;
    if (*app == as) *app = as->next;
    spin_unlock_irqrestore(&pc_lock, flags);

    for (;;) {
        spin_lock_irqsave(&pc_lock, &flags);
        struct pc_page *e = NULL;
        for (u32 b = 0; b < PC_BUCKETS && !e; b++) e = as->pages[b];
        if (!e) {
            spin_unlock_irqrestore(&pc_lock, flags);
            break;
        }
        u64 pa = pc_unlink_locked(as, pc_slot_locked(as, e->index));
        spin_unlock_irqrestore(&pc_lock, flags);
        lru_del(pa);
        pmm_free(pa);
    }
    kfree(as);
}
