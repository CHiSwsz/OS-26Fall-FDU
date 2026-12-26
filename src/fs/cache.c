#include <common/bitmap.h>
#include <common/string.h>
#include <fs/cache.h>
#include <kernel/mem.h>
#include <kernel/printk.h>
#include <kernel/proc.h>

/**
    @brief the private reference to the super block.

    @note we need these two variables because we allow the caller to
            specify the block device and super block to use.
            Correspondingly, you should NEVER use global instance of
            them, e.g. `get_super_block`, `block_device`

    @see init_bcache
 */
static const SuperBlock *sblock;

/**
    @brief the reference to the underlying block device.
 */
static const BlockDevice *device; 

/**
    @brief global lock for block cache.

    Use it to protect anything you need.

    e.g. the list of allocated blocks, etc.
 */
static SpinLock lock;

/**
    @brief the list of all allocated in-memory block.

    We use a linked list to manage all allocated cached blocks.

    You can implement your own data structure if you like better performance.

    @see Block
 */
static ListNode head;

static LogHeader header; // in-memory copy of log header block.

static struct {
    usize running;
    usize reserved;
    bool committing;
    usize generation;
    Semaphore space_available;
    Semaphore commit_done;
} log;

// read the content from disk.
static INLINE void device_read(Block *block) {
    device->read(block->block_no, block->data);
}

// write the content back to disk.
static INLINE void device_write(Block *block) {
    device->write(block->block_no, block->data);
}

// read log header from disk.
static INLINE void read_header() {
    device->read(sblock->log_start, (u8 *)&header);
}

// write log header back to disk.
static INLINE void write_header() {
    device->write(sblock->log_start, (u8 *)&header);
}

// initialize a block struct.
static void init_block(Block *block) {
    block->block_no = 0;
    init_list_node(&block->node);
    block->acquired = false;
    block->pinned = false;

    init_sleeplock(&block->lock);
    block->valid = false;
    memset(block->data, 0, sizeof(block->data));
}

static usize cached;
static usize capacity;

static usize get_num_cached_blocks() {
    acquire_spinlock(&lock);
    usize count = cached;
    release_spinlock(&lock);
    return count;
}

// Called with lock held. The last eligible block is the least recently used.
static Block *lookup_or_create(usize block_no) {
    Block *victim = NULL;
    for (ListNode *node = head.next; node != &head; node = node->next) {
        Block *b = container_of(node, Block, node);
        if (b->block_no == block_no)
            return b;
        if (!b->refcnt && !b->pinned)
            victim = b;
    }

    Block *b;
    if (cached >= EVICTION_THRESHOLD && victim) {
        b = victim;
        b->valid = false;
    } else {
        b = kalloc(sizeof(Block));
        ASSERT(b);
        init_block(b);
        b->refcnt = 0;
        _insert_into_list(&head, &b->node);
        cached++;
    }
    b->block_no = block_no;
    return b;
}

static Block *cache_acquire(usize block_no) {
    acquire_spinlock(&lock);
    Block *b = lookup_or_create(block_no);
    b->refcnt++;
    release_spinlock(&lock);

    unalertable_acquire_sleeplock(&b->lock);
    acquire_spinlock(&lock);
    b->acquired = true;
    release_spinlock(&lock);
    if (!b->valid) {
        device_read(b);
        b->valid = true;
    }
    return b;
}

static void cache_release(Block *b) {
    acquire_spinlock(&lock);
    b->acquired = false;
    release_sleeplock(&b->lock);
    if (--b->refcnt == 0) {
        _detach_from_list(&b->node);
        _insert_into_list(&head, &b->node);
    }
    release_spinlock(&lock);
}

// The nonempty on-disk header is the commit record. Replaying is idempotent.
static void install_log() {
    u8 data[BLOCK_SIZE];
    for (usize i = 0; i < header.num_blocks; i++) {
        device->read(sblock->log_start + 1 + i, data);
        device->write(header.block_no[i], data);
    }
    header.num_blocks = 0;
    write_header();
}

void init_bcache(const SuperBlock *_sblock, const BlockDevice *_device) {
    sblock = _sblock;
    device = _device;
    init_spinlock(&lock);
    init_list_node(&head);
    cached = 0;
    memset(&log, 0, sizeof(log));
    init_sem(&log.space_available, 0);
    init_sem(&log.commit_done, 0);
    ASSERT(sblock->num_log_blocks > 0);
    capacity = sblock->num_log_blocks - 1;
    if (capacity > LOG_MAX_SIZE)
        capacity = LOG_MAX_SIZE;
    read_header();
    ASSERT(header.num_blocks <= capacity);
    if (header.num_blocks)
        install_log();
}

// Lock the semaphore before dropping lock so a broadcast cannot pass us.
static void wait_for_change(Semaphore *sem) {
    _lock_sem(sem);
    release_spinlock(&lock);
    ASSERT(_wait_sem(sem, false));
    acquire_spinlock(&lock);
}

static void cache_begin_op(OpContext *ctx) {
    ASSERT(ctx && capacity >= OP_MAX_NUM_BLOCKS);
    acquire_spinlock(&lock);
    while (log.committing ||
           header.num_blocks + log.reserved + OP_MAX_NUM_BLOCKS > capacity)
        wait_for_change(&log.space_available);
    ctx->ts = log.generation;
    ctx->rm = OP_MAX_NUM_BLOCKS;
    log.reserved += ctx->rm;
    log.running++;
    release_spinlock(&lock);
}

static void cache_sync(OpContext *ctx, Block *block) {
    if (!ctx) {
        device_write(block);
        return;
    }

    acquire_spinlock(&lock);
    usize used = OP_MAX_NUM_BLOCKS - ctx->rm;
    for (usize i = 0; i < used; i++) {
        if (ctx->blocks[i] == block->block_no) {
            release_spinlock(&lock);
            return;
        }
    }
    if (!ctx->rm) {
        release_spinlock(&lock);
        PANIC();
    }
    ctx->blocks[used] = block->block_no;
    ctx->rm--;
    log.reserved--;
    // A pinned block already owns a slot in the current batch.
    if (!block->pinned) {
        header.block_no[header.num_blocks++] = block->block_no;
        block->pinned = true;
    } else {
        post_all_sem(&log.space_available);
    }
    release_spinlock(&lock);
}

static void cache_end_op(OpContext *ctx) {
    ASSERT(ctx);
    acquire_spinlock(&lock);
    log.reserved -= ctx->rm;
    if (--log.running) {
        post_all_sem(&log.space_available);
        while (ctx->ts == log.generation)
            wait_for_change(&log.commit_done);
        release_spinlock(&lock);
        return;
    }

    log.committing = true;
    release_spinlock(&lock);
    // No operations can join this batch while its blocks are being copied.
    for (usize i = 0; i < header.num_blocks; i++) {
        Block *b = cache_acquire(header.block_no[i]);
        device->write(sblock->log_start + 1 + i, b->data);
        cache_release(b);
    }
    if (header.num_blocks) {
        write_header();
        install_log();
    }

    acquire_spinlock(&lock);
    for (ListNode *node = head.next; node != &head; node = node->next) {
        Block *b = container_of(node, Block, node);
        b->pinned = false;
    }
    log.generation++;
    log.committing = false;
    post_all_sem(&log.commit_done);
    post_all_sem(&log.space_available);
    release_spinlock(&lock);
}

static usize cache_alloc(OpContext *ctx) {
    usize number = sblock->num_blocks - sblock->num_data_blocks;
    while (number < sblock->num_blocks) {
        Block *map = cache_acquire(sblock->bitmap_start + number / BIT_PER_BLOCK);
        do {
            usize bit = number % BIT_PER_BLOCK;
            u8 mask = 1u << (bit % 8);
            if (!(map->data[bit / 8] & mask)) {
                map->data[bit / 8] |= mask;
                cache_sync(ctx, map);
                cache_release(map);
                Block *b = cache_acquire(number);
                memset(b->data, 0, BLOCK_SIZE);
                cache_sync(ctx, b);
                cache_release(b);
                return number;
            }
            number++;
        } while (number < sblock->num_blocks && number % BIT_PER_BLOCK);
        cache_release(map);
    }
    PANIC();
}

static void cache_free(OpContext *ctx, usize block_no) {
    if (block_no < sblock->num_blocks - sblock->num_data_blocks ||
        block_no >= sblock->num_blocks)
        return;
    Block *map = cache_acquire(sblock->bitmap_start + block_no / BIT_PER_BLOCK);
    usize bit = block_no % BIT_PER_BLOCK;
    u8 mask = 1u << (bit % 8);
    if (map->data[bit / 8] & mask) {
        map->data[bit / 8] &= ~mask;
        cache_sync(ctx, map);
    }
    cache_release(map);
}

BlockCache bcache = {
    .get_num_cached_blocks = get_num_cached_blocks,
    .acquire = cache_acquire,
    .release = cache_release,
    .begin_op = cache_begin_op,
    .sync = cache_sync,
    .end_op = cache_end_op,
    .alloc = cache_alloc,
    .free = cache_free,
};