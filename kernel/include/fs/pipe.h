/*
 * pipe.h - Public API for anonymous pipes.
 */

#ifndef PERSPICUA_FS_PIPE_H
#define PERSPICUA_FS_PIPE_H

struct vfs_vnode;

// What a pipe holds. A write of up to PIPE_BUF bytes is never interleaved with another.
#define PIPE_CAPACITY (16 * 1024)

// pipe(): a shared buffer and a read and a write descriptor for the current process.
int pipe_create(int pipefd[2]);

// 1 if node is a pipe end, which has no position to seek.
int pipe_is_pipe(const struct vfs_vnode *node);

#endif // PERSPICUA_FS_PIPE_H
