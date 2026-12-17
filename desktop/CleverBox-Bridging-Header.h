#include "cleverbox_bridge.h"
#include <libproc.h>
#include <spawn.h>
#include <util.h>

/* Region.take() in Workspace.swift: the stores and loads of desktop/cleverbox_frames.h in order. */
static inline void cb_barrier(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
