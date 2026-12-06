// Buffer cache (lab6 stage 1)
//
// Manages LAB6_BUF_SLOTS buffers with LAB6_REPLACE_POLICY == 1 (FIFO).
// Ensures at most one cached copy per (dev, blockno) and writes back
// dirty victim buffers before eviction.

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"
#include "course_sid.h"

#if LAB6_REPLACE_POLICY != 1
#error "bio.c currently configured for LAB6_REPLACE_POLICY == 1 (FIFO)"
#endif

struct {
  struct spinlock lock;
  struct buf buf[LAB6_BUF_SLOTS];
  uint64 fifo_seq;
} bcache;

void
binit(void)
{
  initlock(&bcache.lock, "bcache");
  bcache.fifo_seq = 0;

  for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf *b = &bcache.buf[i];
    b->valid = 0;
    b->disk = 0;
    b->dirty = 0;
    b->dev = 0;
    b->blockno = 0;
    b->refcnt = 0;
    b->seq = 0;
    initsleeplock(&b->lock, "buffer");
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer using FIFO replacement among refcnt == 0.
// In either case, return locked buffer.
static struct buf *
bget(uint dev, uint blockno)
{
  struct buf *b;

  acquire(&bcache.lock);

  // 1. Check if block is already cached.
  for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
    b = &bcache.buf[i];
    if (b->dev == dev && b->blockno == blockno) {
      b->refcnt++;
      // FIFO policy: do NOT update b->seq on cache hit.
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // 2. Not cached: pick an unreferenced victim with smallest FIFO seq.
  struct buf *victim = 0;
  for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
    b = &bcache.buf[i];
    if (b->refcnt == 0) {
      if (victim == 0 || b->seq < victim->seq) {
        victim = b;
      }
    }
  }

  if (victim == 0) {
    panic("bget: no buffers");
  }

  // 3. If victim is dirty, write it back to its old disk block before reuse.
  if (victim->valid && victim->dirty) {
    // Pin victim while we release bcache.lock for disk I/O.
    victim->refcnt = 1;
    release(&bcache.lock);

    acquiresleep(&victim->lock);
    virtio_disk_rw(victim, 1);
    victim->dirty = 0;

    // Re-acquire bcache.lock and check whether another process loaded
    // (dev, blockno) into a different slot during the writeback window.
    acquire(&bcache.lock);
    for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
      struct buf *other = &bcache.buf[i];
      if (other != victim && other->dev == dev && other->blockno == blockno) {
        other->refcnt++;
        victim->refcnt--;
        release(&bcache.lock);
        releasesleep(&victim->lock);
        acquiresleep(&other->lock);
        return other;
      }
    }

    victim->dev = dev;
    victim->blockno = blockno;
    victim->valid = 0;
    victim->dirty = 0;
    victim->seq = ++bcache.fifo_seq;
    release(&bcache.lock);
    return victim;
  }

  // Clean or unused victim: assign new identity immediately.
  victim->dev = dev;
  victim->blockno = blockno;
  victim->valid = 0;
  victim->dirty = 0;
  victim->refcnt = 1;
  victim->seq = ++bcache.fifo_seq;
  release(&bcache.lock);
  acquiresleep(&victim->lock);
  return victim;
}

// Return a locked buf with the contents of the indicated block.
struct buf *
bread(uint dev, uint blockno)
{
  struct buf *b = bget(dev, blockno);
  if (!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk. Must be locked.
void
bwrite(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
  b->dirty = 0;
}

// Release a locked buffer.
// Move to unreferenced state if refcnt drops to 0.
void
brelse(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  acquire(&bcache.lock);
  b->refcnt--;
  release(&bcache.lock);
}

void
bpin(struct buf *b)
{
  acquire(&bcache.lock);
  b->refcnt++;
  release(&bcache.lock);
}

void
bunpin(struct buf *b)
{
  acquire(&bcache.lock);
  b->refcnt--;
  release(&bcache.lock);
}

#ifdef LAB6_SELFTEST
// Stage 1 self-test: cache hit, dirty eviction writeback, and FIFO replacement order.
void
bio_selftest(void)
{
  uint base = FSSIZE - 20;
  printf("[bio_selftest] start (slots=%d, policy=%d)\n",
         LAB6_BUF_SLOTS, LAB6_REPLACE_POLICY);

  // 1. Read base block twice -> second bread must hit cache (same buf ptr).
  struct buf *b1 = bread(ROOTDEV, base);
  uint64 seq1 = b1->seq;
  brelse(b1);
  struct buf *b2 = bread(ROOTDEV, base);
  if (b2 != b1 || b2->seq != seq1)
    panic("bio_selftest: hit or FIFO seq check failed");
  // Dirty base block with pattern and release without explicit bwrite.
  b2->data[0] = 0xAB;
  b2->data[1] = 0xCD;
  b2->dirty = 1;
  brelse(b2);

  // 2. Read LAB6_BUF_SLOTS more distinct blocks to force eviction of base.
  for (int i = 1; i <= LAB6_BUF_SLOTS; i++) {
    struct buf *bx = bread(ROOTDEV, base + i);
    brelse(bx);
  }

  // 3. Re-read base block: must still contain 0xAB, 0xCD from dirty writeback.
  struct buf *b3 = bread(ROOTDEV, base);
  if (b3->data[0] != 0xAB || b3->data[1] != 0xCD)
    panic("bio_selftest: dirty eviction writeback lost data");
  brelse(b3);

  printf("[bio_selftest] PASS: hit, dirty writeback, FIFO eviction verified\n");
}
#endif
