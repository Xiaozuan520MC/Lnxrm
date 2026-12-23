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

#include <mm/filepage.h>
#include <mm/pagecache.h>
#include <mm/mm.h>

u64 filepage_get(struct file *f, u64 off)
{ return pagecache_get(f, off); }

void filepage_drop_file(struct file *f)
{ pagecache_drop_file(f); }

u32 filepage_reclaim(void)
{ return pagecache_reclaim(64); }

#ifdef CONFIG_KTEST
u64 filepage_resident(void)
{ return pagecache_pages(); }
#endif
