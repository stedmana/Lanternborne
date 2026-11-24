/* Host test of bb_present_proto.h: a message and a descriptor through a SEQPACKET socketpair.
 * cc -std=c11 -Wall -Wextra -Werror test_proto.c -o /tmp/test_proto && /tmp/test_proto */
#include "bb_present_proto.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>

int main(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    bb_present_msg m = bb_present_make(BB_PRESENT_FRAME);
    m.generation = 7; m.index = 2; m.width = 1920; m.height = 1080; m.frame = 123456789012ull;
    assert(bb_present_send(sv[0], &m, pipefd[1]) == 0);
    bb_present_msg r; int fd = -1;
    assert(bb_present_recv(sv[1], &r, &fd, 0) == 0);
    assert(fd >= 0 && r.type == BB_PRESENT_FRAME && r.generation == 7 && r.frame == 123456789012ull);
    assert(write(fd, "x", 1) == 1);
    char c; assert(read(pipefd[0], &c, 1) == 1 && c == 'x');
    close(fd);
    /* No descriptor, empty socket, foreign message, closed peer. */
    assert(bb_present_send(sv[0], &m, -1) == 0);
    assert(bb_present_recv(sv[1], &r, &fd, 0) == 0 && fd == -1);
    assert(bb_present_recv(sv[1], &r, &fd, MSG_DONTWAIT) == -EAGAIN);
    assert(send(sv[0], "short", 5, 0) == 5);
    assert(bb_present_recv(sv[1], &r, &fd, 0) == -EPROTO);
    /* MODE (version 3) carries the flags in the field INDEX shares. */
    assert(BB_PRESENT_VERSION == 3u);
    bb_present_msg mode = bb_present_make(BB_PRESENT_MODE);
    mode.flags = BB_PRESENT_FLAG_FIFO;
    assert(bb_present_send(sv[0], &mode, -1) == 0);
    assert(bb_present_recv(sv[1], &r, &fd, 0) == 0 && fd == -1);
    assert(r.type == BB_PRESENT_MODE && r.version == 3 && (r.flags & BB_PRESENT_FLAGS_KNOWN) == BB_PRESENT_FLAG_FIFO);
    /* Optional parts (still version 3): SAVE / SAVED / VSYNC and their HELLO flags. An app that knows only FIFO
     * answers a HELLO asking for all of them with FIFO alone. */
    assert((BB_PRESENT_FLAGS_KNOWN & (BB_PRESENT_FLAG_SAVE | BB_PRESENT_FLAG_VSYNC)) ==
           (BB_PRESENT_FLAG_SAVE | BB_PRESENT_FLAG_VSYNC));
    assert(((BB_PRESENT_FLAG_FIFO | BB_PRESENT_FLAG_SAVE | BB_PRESENT_FLAG_VSYNC) & BB_PRESENT_FLAG_FIFO) ==
           BB_PRESENT_FLAG_FIFO);
    /* Every HELLO flag is its own bit (HDR10 came from another lane: 0x8, not SAVE's 0x2). */
    assert((BB_PRESENT_FLAG_HDR10 & (BB_PRESENT_FLAG_FIFO | BB_PRESENT_FLAG_SAVE | BB_PRESENT_FLAG_VSYNC)) == 0 &&
           (BB_PRESENT_FLAG_SAVE & (BB_PRESENT_FLAG_FIFO | BB_PRESENT_FLAG_VSYNC)) == 0 &&
           (BB_PRESENT_FLAG_FIFO & BB_PRESENT_FLAG_VSYNC) == 0 && (BB_PRESENT_FLAGS_KNOWN & BB_PRESENT_FLAG_HDR10));
    bb_present_msg save = bb_present_make(BB_PRESENT_SAVE);
    save.frame = 5;
    assert(bb_present_send(sv[0], &save, -1) == 0);
    assert(bb_present_recv(sv[1], &r, &fd, 0) == 0 && fd == -1 && r.type == BB_PRESENT_SAVE && r.frame == 5);
    bb_present_msg vsync = bb_present_make(BB_PRESENT_VSYNC);
    vsync.frame = 987654321ull;
    assert(bb_present_send_nowait(sv[0], &vsync) == 0);
    assert(bb_present_recv(sv[1], &r, &fd, 0) == 0 && r.type == BB_PRESENT_VSYNC && r.frame == 987654321ull);
    /* A full socket drops a VSYNC instead of waiting. */
    int sent = 0, rc;
    while ((rc = bb_present_send_nowait(sv[0], &vsync)) == 0) sent++;
    assert(rc == -EAGAIN && sent > 0);
    while (bb_present_recv(sv[1], &r, &fd, MSG_DONTWAIT) == 0) sent--;
    assert(sent == 0);
    close(sv[0]);
    assert(bb_present_recv(sv[1], &r, &fd, 0) == -ECONNRESET);
    puts("bb_present_proto: ok");
    return 0;
}
