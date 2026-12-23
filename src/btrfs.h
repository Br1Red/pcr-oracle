/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef BTRFS_H
#define BTRFS_H

#include <stdio.h>
#include "types.h"

/* The filesystem queries needed to resolve paths; replaceable for testing */
typedef struct btrfs_fs_ops {
	bool	(*exists)(const char *path);
	/* Top directory of a subvolume */
	bool	(*is_subvolume_root)(const char *path);
	/* Empty directory standing in for a subvolume nested in the original of a snapshot */
	bool	(*is_empty_subvolume_stub)(const char *path);
} btrfs_fs_ops_t;

extern const btrfs_fs_ops_t	btrfs_system_fs_ops;

/*
 * Map a path as seen by grub on Btrfs (relative to the top level of the
 * filesystem, e.g. /@/.snapshots/1/snapshot/boot/grub/grub.cfg) to the
 * path where it is visible in the running system. mountinfo is the
 * content of /proc/self/mountinfo.
 *
 * If the file is not the one grub read but one from the subvolume now
 * mounted on that path, the mount point is stored in redirect_mount.
 * Otherwise redirect_mount is set to an empty string.
 */
extern bool	btrfs_resolve_event_path(const char *path, FILE *mountinfo,
				const btrfs_fs_ops_t *ops,
				char *resolved, size_t resolved_size,
				char *redirect_mount, size_t redirect_size);

#endif /* BTRFS_H */
