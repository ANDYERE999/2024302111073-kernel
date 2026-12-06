#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

static void
fail(const char *msg)
{
  printf("FSTEST FAIL: %s\n", msg);
  exit(1);
}

// 1. Basic file create, write, fstat, read-back verification.
static void
test_basic_rw_fstat(void)
{
  int fd = open("fstest_basic", O_CREATE | O_RDWR);
  if (fd < 0)
    fail("open create fstest_basic");

  const char msg[] = "Hello Lab6 Filesystem!";
  int len = strlen(msg);
  if (write(fd, msg, len) != len)
    fail("write fstest_basic");

  struct stat st;
  if (fstat(fd, &st) < 0)
    fail("fstat fstest_basic");
  if (st.type != T_FILE || st.nlink != 1 || st.size != (uint)len)
    fail("fstat metadata mismatch");
  close(fd);

  fd = open("fstest_basic", O_RDONLY);
  if (fd < 0)
    fail("reopen fstest_basic");
  char buf[64];
  memset(buf, 0, sizeof(buf));
  if (read(fd, buf, sizeof(buf)) != len)
    fail("read fstest_basic");
  if (strcmp(buf, msg) != 0)
    fail("readback content mismatch");
  close(fd);

  if (unlink("fstest_basic") < 0)
    fail("unlink fstest_basic");
  printf("FSTEST 1 PASS: basic rw + fstat\n");
}

// 2. Hard link & open-unlink-read-close deferred reclamation.
static void
test_link_open_unlink(void)
{
  int fd = open("fstest_orig", O_CREATE | O_RDWR);
  if (fd < 0)
    fail("create fstest_orig");
  if (write(fd, "DEFERRED", 8) != 8)
    fail("write fstest_orig");
  close(fd);

  if (link("fstest_orig", "fstest_link") < 0)
    fail("link fstest_orig -> fstest_link");

  fd = open("fstest_orig", O_RDONLY);
  if (fd < 0)
    fail("open fstest_orig for deferred test");

  struct stat st;
  if (fstat(fd, &st) < 0 || st.nlink != 2)
    fail("expected nlink == 2");

  if (unlink("fstest_orig") < 0)
    fail("unlink fstest_orig");
  if (unlink("fstest_link") < 0)
    fail("unlink fstest_link");

  // File is still open in fd: nlink == 0, but data must still be readable until close.
  if (fstat(fd, &st) < 0 || st.nlink != 0)
    fail("expected nlink == 0 while still open");

  char buf[16];
  memset(buf, 0, sizeof(buf));
  if (read(fd, buf, 8) != 8 || strcmp(buf, "DEFERRED") != 0)
    fail("read after unlink failed");
  close(fd);

  if (open("fstest_orig", O_RDONLY) >= 0)
    fail("fstest_orig should not exist after close");
  printf("FSTEST 2 PASS: link + open-unlink deferred free\n");
}

// 3. Large file > 12KB (16KB) covering single-indirect block & reclamation on unlink.
static void
test_large_indirect(void)
{
  static char wbuf[512];
  static char rbuf[512];

  // Repeat twice to verify indirect + data blocks are reclaimed on unlink.
  for (int round = 0; round < 2; round++) {
    int fd = open("fstest_big", O_CREATE | O_RDWR);
    if (fd < 0)
      fail("create fstest_big");

    // 32 * 512 = 16 KB (crosses NDIRECT = 12 KB boundary).
    for (int blk = 0; blk < 32; blk++) {
      for (int j = 0; j < 512; j++) {
        wbuf[j] = (char)((blk * 17 + j + round) & 0xff);
      }
      if (write(fd, wbuf, 512) != 512)
        fail("write fstest_big");
    }

    struct stat st;
    if (fstat(fd, &st) < 0 || st.size != 16384)
      fail("fstat fstest_big size != 16384");
    close(fd);

    fd = open("fstest_big", O_RDONLY);
    if (fd < 0)
      fail("reopen fstest_big");
    for (int blk = 0; blk < 32; blk++) {
      if (read(fd, rbuf, 512) != 512)
        fail("read fstest_big");
      for (int j = 0; j < 512; j++) {
        char expect = (char)((blk * 17 + j + round) & 0xff);
        if (rbuf[j] != expect)
          fail("fstest_big byte mismatch");
      }
    }
    close(fd);

    if (unlink("fstest_big") < 0)
      fail("unlink fstest_big");
  }
  printf("FSTEST 3 PASS: 16KB indirect block rw + reclaim\n");
}

// 4. mkdir, chdir nested paths, and non-empty directory unlink rejection.
static void
test_dir_chdir_nonempty(void)
{
  if (mkdir("/fstest_dir") < 0)
    fail("mkdir /fstest_dir");
  if (mkdir("/fstest_dir/sub") < 0)
    fail("mkdir /fstest_dir/sub");

  if (chdir("/fstest_dir/sub") < 0)
    fail("chdir /fstest_dir/sub");

  int fd = open("nested", O_CREATE | O_RDWR);
  if (fd < 0)
    fail("create nested file in /fstest_dir/sub");
  if (write(fd, "OK", 2) != 2)
    fail("write nested");
  close(fd);

  if (chdir("/") < 0)
    fail("chdir /");

  // Non-empty directory unlink must fail.
  if (unlink("/fstest_dir/sub") >= 0)
    fail("unlink non-empty dir /fstest_dir/sub should fail");
  if (unlink("/fstest_dir") >= 0)
    fail("unlink non-empty dir /fstest_dir should fail");

  if (unlink("/fstest_dir/sub/nested") < 0)
    fail("unlink /fstest_dir/sub/nested");
  if (unlink("/fstest_dir/sub") < 0)
    fail("unlink empty /fstest_dir/sub");
  if (unlink("/fstest_dir") < 0)
    fail("unlink empty /fstest_dir");

  printf("FSTEST 4 PASS: mkdir/chdir + non-empty dir protection\n");
}

int
main(int argc, char *argv[])
{
  (void)argc;
  (void)argv;
  test_basic_rw_fstat();
  test_link_open_unlink();
  test_large_indirect();
  test_dir_chdir_nonempty();
  printf("ALL FSTEST PASS\n");
  exit(0);
}
