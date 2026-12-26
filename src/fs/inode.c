#include <common/string.h>
#include <fs/inode.h>
#include <kernel/mem.h>
#include <kernel/printk.h>

/**
    @brief the private reference to the super block.

    @note we need these two variables because we allow the caller to
            specify the block cache and super block to use.
            Correspondingly, you should NEVER use global instance of
            them.

    @see init_inodes
 */
static const SuperBlock* sblock;

/**
    @brief the reference to the underlying block cache.
 */
static const BlockCache* cache;

/**
    @brief global lock for inode layer.

    Use it to protect anything you need.

    e.g. the list of allocated blocks, ref counts, etc.
 */
static SpinLock lock;

/**
    @brief the list of all allocated in-memory inodes.

    We use a linked list to manage all allocated inodes.

    You can implement your own data structure if you want better performance.

    @see Inode
 */
static ListNode head;
// A zero-reference node stays on the list until its final put finishes I/O.
static Semaphore reclaim_done;

// return which block `inode_no` lives on.
static INLINE usize to_block_no(usize inode_no) {
    return sblock->inode_start + (inode_no / (INODE_PER_BLOCK));
}

// return the pointer to on-disk inode.
static INLINE InodeEntry* get_entry(Block* block, usize inode_no) {
    return ((InodeEntry*)block->data) + (inode_no % INODE_PER_BLOCK);
}

// return address array in indirect block.
static INLINE u32* get_addrs(Block* block) {
    return ((IndirectBlock*)block->data)->addrs;
}

// initialize inode tree.
void init_inodes(const SuperBlock* _sblock, const BlockCache* _cache) {
    init_spinlock(&lock);
    init_list_node(&head);
    init_sem(&reclaim_done, 0);
    sblock = _sblock;
    cache = _cache;

    if (ROOT_INODE_NO < sblock->num_inodes)
        inodes.root = inodes.get(ROOT_INODE_NO);
    else
        printk("(warn) init_inodes: no root inode.\n");
}

// initialize in-memory inode.
static void init_inode(Inode* inode) {
    init_sleeplock(&inode->lock);
    init_rc(&inode->rc);
    init_list_node(&inode->node);
    inode->inode_no = 0;
    inode->valid = false;
}

// see `inode.h`.
static usize inode_alloc(OpContext* ctx, InodeType type) {
    ASSERT(type != INODE_INVALID);

    usize ino = 1;
    while (ino < sblock->num_inodes) {
        Block* block = cache->acquire(to_block_no(ino));
        do {
            InodeEntry* entry = get_entry(block, ino);
            if (entry->type == INODE_INVALID) {
                *entry = (InodeEntry){ .type = type };
                cache->sync(ctx, block);
                cache->release(block);
                return ino;
            }
            ino++;
        } while (ino < sblock->num_inodes && ino % INODE_PER_BLOCK);
        cache->release(block);
    }
    PANIC();
}

// see `inode.h`.
static void inode_sync(OpContext* ctx, Inode* inode, bool do_write) {
    if (!do_write && inode->valid)
        return;
    ASSERT(!do_write || inode->valid);

    Block* block = cache->acquire(to_block_no(inode->inode_no));
    InodeEntry* slot = get_entry(block, inode->inode_no);
    if (do_write) {
        *slot = inode->entry;
        cache->sync(ctx, block);
    } else {
        inode->entry = *slot;
        inode->valid = true;
    }
    cache->release(block);
}

// see `inode.h`.
static void inode_lock(Inode* inode) {
    ASSERT(__atomic_load_n(&inode->rc.count, __ATOMIC_RELAXED) > 0);
    unalertable_acquire_sleeplock(&inode->lock);
    inode_sync(NULL, inode, false);
}

// see `inode.h`.
static void inode_unlock(Inode* inode) {
    ASSERT(__atomic_load_n(&inode->rc.count, __ATOMIC_RELAXED) > 0);
    release_sleeplock(&inode->lock);
}

// Called with the list lock held.
static Inode* find_inode(usize inode_no) {
    for (ListNode* node = head.next; node != &head; node = node->next) {
        Inode* inode = container_of(node, Inode, node);
        if (inode->inode_no == inode_no)
            return inode;
    }
    return NULL;
}

// see `inode.h`.
static Inode* inode_get(usize inode_no) {
    ASSERT(inode_no > 0);
    ASSERT(inode_no < sblock->num_inodes);
    acquire_spinlock(&lock);
    Inode* inode = find_inode(inode_no);
    while (inode && !inode->rc.count) {
        // Register before dropping the list lock to avoid a lost wakeup.
        _lock_sem(&reclaim_done);
        release_spinlock(&lock);
        ASSERT(_wait_sem(&reclaim_done, false));
        acquire_spinlock(&lock);
        inode = find_inode(inode_no);
    }
    if (!inode) {
        inode = kalloc(sizeof(Inode));
        ASSERT(inode);
        init_inode(inode);
        inode->inode_no = inode_no;
        _insert_into_list(&head, &inode->node);
    }
    increment_rc(&inode->rc);
    release_spinlock(&lock);
    return inode;
}

// see `inode.h`.
static void inode_clear(OpContext* ctx, Inode* inode) {
    InodeEntry* entry = &inode->entry;
    for (usize i = 0; i < INODE_NUM_DIRECT; i++) {
        if (entry->addrs[i]) {
            cache->free(ctx, entry->addrs[i]);
            entry->addrs[i] = 0;
        }
    }
    if (entry->indirect) {
        Block* index = cache->acquire(entry->indirect);
        u32* addrs = get_addrs(index);
        for (usize i = 0; i < INODE_NUM_INDIRECT; i++) {
            if (addrs[i])
                cache->free(ctx, addrs[i]);
        }
        cache->release(index);
        cache->free(ctx, entry->indirect);
        entry->indirect = 0;
    }
    entry->num_bytes = 0;
    inode_sync(ctx, inode, true);
}

// see `inode.h`.
static Inode* inode_share(Inode* inode) {
    acquire_spinlock(&lock);
    ASSERT(inode->rc.count > 0);
    increment_rc(&inode->rc);
    release_spinlock(&lock);
    return inode;
}

// see `inode.h`.
static void inode_put(OpContext* ctx, Inode* inode) {
    acquire_spinlock(&lock);
    ASSERT(inode->rc.count > 0);
    bool last = decrement_rc(&inode->rc);
    release_spinlock(&lock);
    if (!last)
        return;

    // No other holder remains. Even a never-locked inode may still have links.
    unalertable_acquire_sleeplock(&inode->lock);
    inode_sync(NULL, inode, false);
    if (inode->entry.type != INODE_INVALID && !inode->entry.num_links) {
        inode->entry.type = INODE_INVALID;
        inode_clear(ctx, inode);
    }
    release_sleeplock(&inode->lock);

    acquire_spinlock(&lock);
    _detach_from_list(&inode->node);
    release_spinlock(&lock);
    post_all_sem(&reclaim_done);
    kfree(inode);
}

/**
    @brief get which block is the offset of the inode in.

    e.g. `inode_map(ctx, my_inode, 1234, &modified)` will return the block_no
    of the block that contains the 1234th byte of the file
    represented by `my_inode`.

    If a block has not been allocated for that byte, `inode_map` will
    allocate a new block and update `my_inode`, at which time, `modified`
    will be set to true.

    HOWEVER, if `ctx == NULL`, `inode_map` will NOT try to allocate any new block,
    and when it finds that the block has not been allocated, it will return 0.
    
    @param[out] modified true if some new block is allocated and `inode`
    has been changed.

    @return usize the block number of that block, or 0 if `ctx == NULL` and
    the required block has not been allocated.

    @note the caller must hold the lock of `inode`.
 */
static usize inode_map(OpContext* ctx,
                       Inode* inode,
                       usize offset,
                       bool* modified) {
    ASSERT(offset < INODE_MAX_BYTES);
    InodeEntry* entry = &inode->entry;
    usize i = offset / BLOCK_SIZE;
    *modified = false;
    if (i < INODE_NUM_DIRECT) {
        if (!entry->addrs[i] && ctx) {
            entry->addrs[i] = cache->alloc(ctx);
            *modified = true;
        }
        return entry->addrs[i];
    }

    if (!entry->indirect) {
        if (!ctx)
            return 0;
        entry->indirect = cache->alloc(ctx);
        *modified = true;
    }
    Block* index = cache->acquire(entry->indirect);
    u32* addr = &get_addrs(index)[i - INODE_NUM_DIRECT];
    if (!*addr && ctx) {
        *addr = cache->alloc(ctx);
        cache->sync(ctx, index);
    }
    usize block_no = *addr;
    cache->release(index);
    return block_no;
}

// see `inode.h`.
static usize inode_read(Inode* inode, u8* dest, usize offset, usize count) {
    InodeEntry* entry = &inode->entry;
    ASSERT(offset <= entry->num_bytes);
    count = MIN(count, entry->num_bytes - offset);
    usize end = offset + count;
    ASSERT(end <= entry->num_bytes);
    ASSERT(offset <= end);

    while (offset < end) {
        usize pos = offset % BLOCK_SIZE;
        usize n = MIN(end - offset, BLOCK_SIZE - pos);
        bool modified;
        usize block_no = inode_map(NULL, inode, offset, &modified);
        if (block_no) {
            Block* block = cache->acquire(block_no);
            memcpy(dest, block->data + pos, n);
            cache->release(block);
        } else {
            memset(dest, 0, n);
        }
        offset += n;
        dest += n;
    }
    return count;
}

// see `inode.h`.
static usize inode_write(OpContext* ctx,
                         Inode* inode,
                         u8* src,
                         usize offset,
                         usize count) {
    InodeEntry* entry = &inode->entry;
    usize end = offset + count;
    ASSERT(offset <= entry->num_bytes);
    ASSERT(end <= INODE_MAX_BYTES);
    ASSERT(offset <= end);

    bool dirty = false;
    while (offset < end) {
        usize pos = offset % BLOCK_SIZE;
        usize n = MIN(end - offset, BLOCK_SIZE - pos);
        bool modified;
        usize block_no = inode_map(ctx, inode, offset, &modified);
        if (!block_no)
            break;
        dirty |= modified;
        Block* block = cache->acquire(block_no);
        memcpy(block->data + pos, src, n);
        cache->sync(ctx, block);
        cache->release(block);
        offset += n;
        src += n;
    }
    if (offset > entry->num_bytes) {
        entry->num_bytes = offset;
        dirty = true;
    }
    if (dirty)
        inode_sync(ctx, inode, true);
    return count - (end - offset);
}

// Remember the first hole, but keep scanning for duplicate names.
static usize scan_directory(Inode* inode, const char* name, usize* index, usize* hole) {
    ASSERT(inode->entry.type == INODE_DIRECTORY);
    DirEntry entries[BLOCK_SIZE / sizeof(DirEntry)];
    usize size = inode->entry.num_bytes;
    for (usize off = 0; off < size; off += BLOCK_SIZE) {
        usize bytes = inode_read(inode, (u8*)entries, off, sizeof(entries));
        for (usize i = 0; i < bytes / sizeof(DirEntry); i++) {
            usize slot = off / sizeof(DirEntry) + i;
            if (!entries[i].inode_no) {
                if (hole && *hole == (usize)-1)
                    *hole = slot;
            } else if (!strncmp(entries[i].name, name, FILE_NAME_MAX_LENGTH)) {
                if (index)
                    *index = slot;
                return entries[i].inode_no;
            }
        }
    }
    return 0;
}

// see `inode.h`.
static usize inode_lookup(Inode* inode, const char* name, usize* index) {
    return scan_directory(inode, name, index, NULL);
}

// see `inode.h`.
static usize inode_insert(OpContext* ctx,
                          Inode* inode,
                          const char* name,
                          usize inode_no) {
    InodeEntry* entry = &inode->entry;
    ASSERT(entry->type == INODE_DIRECTORY);

    DirEntry item = { .inode_no = inode_no };
    strncpy(item.name, name, sizeof(item.name));
    if (item.name[sizeof(item.name) - 1] || !inode_no || item.inode_no != inode_no)
        return (usize)-1;

    usize slot = (usize)-1;
    if (scan_directory(inode, name, NULL, &slot))
        return (usize)-1;
    if (slot == (usize)-1)
        slot = entry->num_bytes / sizeof(DirEntry);
    if (slot >= INODE_MAX_BYTES / sizeof(DirEntry))
        return (usize)-1;

    usize written = inode_write(ctx, inode, (u8*)&item, slot * sizeof(item), sizeof(item));
    return written == sizeof(item) ? slot : (usize)-1;
}

// see `inode.h`.
static void inode_remove(OpContext* ctx, Inode* inode, usize index) {
    ASSERT(inode->entry.type == INODE_DIRECTORY);
    if (index >= inode->entry.num_bytes / sizeof(DirEntry))
        return;

    DirEntry item;
    usize offset = index * sizeof(item);
    inode_read(inode, (u8*)&item, offset, sizeof(item));
    if (item.inode_no) {
        item = (DirEntry){ 0 };
        inode_write(ctx, inode, (u8*)&item, offset, sizeof(item));
    }
}

InodeTree inodes = {
    .alloc = inode_alloc,
    .lock = inode_lock,
    .unlock = inode_unlock,
    .sync = inode_sync,
    .get = inode_get,
    .clear = inode_clear,
    .share = inode_share,
    .put = inode_put,
    .read = inode_read,
    .write = inode_write,
    .lookup = inode_lookup,
    .insert = inode_insert,
    .remove = inode_remove,
};
