#ifndef BUF_H
#define BUF_H

#include "types.h"
#include "sleeplock.h"
#include "fs.h"

struct buf {
  int valid;   // has data been read from disk?
  int disk;    // does disk "own" buf?
  int dirty;   // has data been modified and not yet written back?
  uint dev;
  uint blockno;
  struct sleeplock lock;
  uint refcnt;
  uint64 seq;  // FIFO load sequence number (LAB6_REPLACE_POLICY == 1)
  uchar data[BSIZE];
};

#endif
