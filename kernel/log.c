// Write-Ahead Logging (WAL) for crash consistency (lab6 stage 2 & 3)

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "course_sid.h"

// [Lab6 缓存/日志协同限流] 本学号 LAB6_BUF_SLOTS=9 < LAB6_LOG_BLOCKS=25，
// 故 LOG_PIN_CAP = min(9-3, 25) = 6，始终预留 3 个非固定槽位防止 bget: no buffers
#define LOG_PIN_CAP   ((LAB6_BUF_SLOTS - 3 < LAB6_LOG_BLOCKS) ? (LAB6_BUF_SLOTS - 3) : LAB6_LOG_BLOCKS)
#define OP_MAX_BLOCKS ((LOG_PIN_CAP < MAXOPBLOCKS) ? LOG_PIN_CAP : MAXOPBLOCKS)

#define CRASH_LOG_WRITING  1
#define CRASH_LOG_WRITTEN  2
#define CRASH_HEADER_DONE  3
#define CRASH_INSTALL_HALF 4
#define CRASH_INSTALL_DONE 5

struct logheader {
  int n;
  int block[LAB6_LOG_BLOCKS];
};

struct log {
  struct spinlock lock;
  int start;
  int size;
  int outstanding; // how many FS sys calls are executing.
  int committing;  // in commit(), please wait.
  int dev;
  struct logheader lh;
};

static struct log log;

static void recover_from_log(void);
static void commit(void);

void
initlog(int dev, struct superblock *sb)
{
  if (sizeof(struct logheader) >= BSIZE)
    panic("initlog: too big logheader");

  initlock(&log.lock, "log");
  log.start = sb->logstart;
  log.size = sb->nlog;
  log.dev = dev;
  recover_from_log();
}

// Copy committed blocks from log to their home location.
static void
install_trans(int recovering)
{
  int half = (log.lh.n + 1) / 2;

  for (int tail = 0; tail < log.lh.n; tail++) {
    struct buf *lbuf = bread(log.dev, log.start + tail + 1); // read log block
    struct buf *dbuf = bread(log.dev, log.lh.block[tail]);  // read dst
    memmove(dbuf->data, lbuf->data, BSIZE);                 // copy block to dst
    bwrite(dbuf);                                           // write dst to disk
    if (!recovering)
      bunpin(dbuf);
    brelse(lbuf);
    brelse(dbuf);

    if (!recovering && tail + 1 == half && crash_should_fire(CRASH_INSTALL_HALF)) {
      crash_at(CRASH_INSTALL_HALF);
    }
  }
}

// Read the log header from disk into the in-memory log header.
static void
read_head(void)
{
  struct buf *buf = bread(log.dev, log.start);
  struct logheader *lh = (struct logheader *)(buf->data);
  log.lh.n = lh->n;
  for (int i = 0; i < log.lh.n && i < LAB6_LOG_BLOCKS; i++) {
    log.lh.block[i] = lh->block[i];
  }
  brelse(buf);
}

// Write in-memory log header to disk.
// This is the true point at which the current transaction commits.
static void
write_head(void)
{
  struct buf *buf = bread(log.dev, log.start);
  struct logheader *hb = (struct logheader *)(buf->data);
  hb->n = log.lh.n;
  for (int i = 0; i < log.lh.n; i++) {
    hb->block[i] = log.lh.block[i];
  }
  bwrite(buf);
  brelse(buf);
}

// [Lab6 阶段二] 开机崩溃恢复：若日志头 header.n > 0，说明断电发生在提交点之后，
// 调用 install_trans(1) 幂等重放至原位并清零日志头
static void
recover_from_log(void)
{
  read_head();
  if (log.lh.n > 0) {
    if (log.lh.n > LAB6_LOG_BLOCKS)
      panic("recover_from_log: invalid n");
    install_trans(1); // if committed, copy from log to disk
    log.lh.n = 0;
    write_head();     // clear the log
  }
}

// [Lab6 阶段二] 事务准入控制：提交中或预留固定块数超过 LOG_PIN_CAP 时休眠等待
void
begin_op(void)
{
  acquire(&log.lock);
  while (1) {
    if (log.committing) {
      sleep(&log, &log.lock);
    } else if (log.lh.n + (log.outstanding + 1) * OP_MAX_BLOCKS > LOG_PIN_CAP) {
      // Wait until commit frees buffer cache pins and log space.
      sleep(&log, &log.lock);
    } else {
      log.outstanding += 1;
      release(&log.lock);
      break;
    }
  }
}

// Called at the end of each FS system call.
// Commits if this was the last outstanding operation.
void
end_op(void)
{
  int do_commit = 0;

  acquire(&log.lock);
  log.outstanding -= 1;
  if (log.committing)
    panic("log.committing");
  if (log.outstanding == 0) {
    do_commit = 1;
    log.committing = 1;
  } else {
    // begin_op() may be waiting for log space,
    // and decrementing log.outstanding has decreased
    // the amount of reserved space.
    wakeup(&log);
  }
  release(&log.lock);

  if (do_commit) {
    // Call commit w/o holding locks, since not allowed
    // to sleep with locks held.
    commit();
    acquire(&log.lock);
    log.committing = 0;
    wakeup(&log);
    release(&log.lock);
  }
}

// Copy modified blocks from cache to log.
static void
write_log(void)
{
  int half = (log.lh.n + 1) / 2;

  for (int tail = 0; tail < log.lh.n; tail++) {
    struct buf *to = bread(log.dev, log.start + tail + 1); // log block
    struct buf *from = bread(log.dev, log.lh.block[tail]); // cache block
    memmove(to->data, from->data, BSIZE);
    bwrite(to); // write the log
    brelse(from);
    brelse(to);

    if (tail + 1 == half && crash_should_fire(CRASH_LOG_WRITING)) {
      crash_at(CRASH_LOG_WRITING);
    }
  }
}

// [Lab6 WAL 四步提交协议 + 阶段三断电注入点]
static void
commit(void)
{
  if (log.lh.n > 0) {
    write_log(); // 步骤 1：将脏块拷贝到磁盘日志数据区（含 Stage 1 检查点）
    if (crash_should_fire(CRASH_LOG_WRITTEN))
      crash_at(CRASH_LOG_WRITTEN); // Stage 2：日志数据已落盘、提交头未写前断电

    write_head(); // 步骤 2：【原子提交点】将 header.n > 0 写入磁盘日志头块
    if (crash_should_fire(CRASH_HEADER_DONE))
      crash_at(CRASH_HEADER_DONE); // Stage 3：提交头刚落盘、原位安装前断电

    install_trans(0); // 步骤 3：拷贝回原位块并 bunpin 解除固定（含 Stage 4 检查点）
    if (crash_should_fire(CRASH_INSTALL_DONE))
      crash_at(CRASH_INSTALL_DONE); // Stage 5：原位写完、清零日志头前断电

    log.lh.n = 0;
    write_head(); // 步骤 4：清零磁盘日志头，标志事务彻底结束
  }
}

// Caller has modified b->data and is done with the buffer.
// Record the block number and pin in the cache by increasing refcnt.
// commit()/write_log() will do the disk write.
void
log_write(struct buf *b)
{
  int i;

  acquire(&log.lock);
  for (i = 0; i < log.lh.n; i++) {
    if (log.lh.block[i] == (int)b->blockno) {
      // [Lab6 同块写吸收] 同一块在当前事务内重复修改，直接复用原下标，不重复占槽也不重复 bpin
      break;
    }
  }
  if (i == log.lh.n) {
    if (log.lh.n >= LAB6_LOG_BLOCKS || log.lh.n >= LOG_PIN_CAP || log.lh.n >= log.size - 1)
      panic("too big a transaction");
    log.lh.block[log.lh.n++] = b->blockno;
    bpin(b); // 固定脏块在缓存中，严禁在事务提交前被 bget 淘汰写回原位
  }
  b->dirty = 1;
  release(&log.lock);
}

#ifdef LAB6_SELFTEST
// Stage 2 self-test: verify log absorption and commit persistence.
void
log_selftest(void)
{
  uint test_bno = FSSIZE - 15;
  printf("[log_selftest] start (LOG_PIN_CAP=%d, OP_MAX_BLOCKS=%d)\n",
         LOG_PIN_CAP, OP_MAX_BLOCKS);

  begin_op();
  for (int i = 0; i < 5; i++) {
    struct buf *b = bread(ROOTDEV, test_bno);
    b->data[0] = (uchar)(0x50 + i);
    log_write(b);
    brelse(b);
  }
  if (log.lh.n != 1)
    panic("log_selftest: expected log absorption to keep lh.n == 1");
  end_op();

  struct buf *check = bread(ROOTDEV, test_bno);
  if (check->data[0] != 0x54)
    panic("log_selftest: final value not persisted");
  brelse(check);

  printf("[log_selftest] PASS: 5 writes absorbed into 1 slot, final byte=0x54\n");
}
#endif
