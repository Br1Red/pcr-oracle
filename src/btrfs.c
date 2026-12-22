/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Resolving the paths grub reports for files on Btrfs
 */

#include <sys/stat.h>
#include <sys/statfs.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/magic.h>
#include <linux/btrfs_tree.h>

#include "btrfs.h"
#include "util.h"

struct mount_entry {
	char *		root;
	char *		mount_point;
	bool		is_btrfs;
};

/* Decode the \ooo octal escapes used by /proc/self/mountinfo */
static void
mountinfo_unescape(char *s)
{
	char *out = s;

	while (*s) {
		if (s[0] == '\\' && s[1] >= '0' && s[1] <= '3'
		 && s[2] >= '0' && s[2] <= '7' && s[3] >= '0' && s[3] <= '7') {
			*out++ = ((s[1] - '0') << 6) | ((s[2] - '0') << 3) | (s[3] - '0');
			s += 4;
		} else {
			*out++ = *s++;
		}
	}
	*out = '\0';
}

/* Fields: id parent major:minor root mount_point options [optional...] - fstype ... */
static bool
mount_entry_parse(char *line, struct mount_entry *entry)
{
	char *field[5], *word, *save = NULL;
	unsigned int i = 0;

	line[strcspn(line, "\n")] = '\0';
	while (i < 5 && (word = strtok_r(i ? NULL : line, " ", &save)) != NULL)
		field[i++] = word;
	if (i < 5)
		return false;

	while ((word = strtok_r(NULL, " ", &save)) != NULL && strcmp(word, "-"))
		;
	if (word == NULL || (word = strtok_r(NULL, " ", &save)) == NULL)
		return false;

	mountinfo_unescape(field[3]);
	mountinfo_unescape(field[4]);
	entry->root = strdup(field[3]);
	entry->mount_point = strdup(field[4]);
	entry->is_btrfs = !strcmp(word, "btrfs");
	return entry->root && entry->mount_point;
}

static void
mount_entries_free(struct mount_entry *entries, size_t count)
{
	size_t i;

	for (i = 0; i < count; ++i) {
		free(entries[i].root);
		free(entries[i].mount_point);
	}
	free(entries);
}

static struct mount_entry *
mount_entries_read(FILE *mountinfo, size_t *count_ret)
{
	struct mount_entry *entries = NULL, *grown;
	char *line = NULL;
	size_t line_size = 0, count = 0;

	while (getline(&line, &line_size, mountinfo) >= 0) {
		struct mount_entry entry = { 0 };

		if (!mount_entry_parse(line, &entry)
		 || !(grown = realloc(entries, (count + 1) * sizeof(*entries)))) {
			free(entry.root);
			free(entry.mount_point);
			continue;
		}
		entries = grown;
		entries[count++] = entry;
	}
	free(line);

	*count_ret = count;
	return entries;
}

/* If prefix is a leading sequence of components of path, return the remainder of path */
static const char *
path_strip_prefix(const char *path, const char *prefix)
{
	size_t len = strlen(prefix);

	if (prefix[0] != '/')
		return NULL;
	if (!strcmp(prefix, "/"))
		return path;
	if (strncmp(path, prefix, len) || (path[len] != '\0' && path[len] != '/'))
		return NULL;
	return path + len;
}

static bool
path_has_dotdot(const char *path)
{
	const char *s;

	for (s = path; (s = strstr(s, "..")) != NULL; s += 2) {
		if ((s == path || s[-1] == '/') && (s[2] == '\0' || s[2] == '/'))
			return true;
	}
	return false;
}

static bool
path_join(char *buf, size_t size, const char *dir, const char *rest)
{
	int n = snprintf(buf, size, "%s%s", strcmp(dir, "/") ? dir : "", rest);

	return n >= 0 && (size_t) n < size;
}

/*
 * Find the entry with the longest root (by_root) or mount point that is
 * a prefix of path. Later entries are mounted on top of earlier ones.
 */
static const struct mount_entry *
mount_entry_lookup(const struct mount_entry *entries, size_t count, const char *path,
		bool by_root, const char **rest_ret)
{
	const struct mount_entry *found = NULL;
	size_t found_len = 0, i;

	for (i = 0; i < count; ++i) {
		const char *prefix = by_root? entries[i].root : entries[i].mount_point;
		const char *rest;

		if (by_root && !entries[i].is_btrfs)
			continue;
		if ((rest = path_strip_prefix(path, prefix)) == NULL || strlen(prefix) < found_len)
			continue;
		found = &entries[i];
		found_len = strlen(prefix);
		*rest_ret = rest;
	}
	return found;
}

/*
 * A snapshot does not contain subvolumes nested in the original, such as
 * /boot/grub/x86_64-efi. The kernel shows an empty directory, but grub
 * follows the reference into the original subvolume. So if the path lies
 * below such a directory, use what is mounted on that path now.
 *
 * On success, resolved is replaced with that path and the mount is returned.
 */
static const struct mount_entry *
nested_subvolume_path(const struct mount_entry *entries, size_t count,
		const struct mount_entry *mount, const btrfs_fs_ops_t *ops,
		char *resolved)
{
	const struct mount_entry *cover;
	char subvol[PATH_MAX], stub[PATH_MAX];
	size_t floor = strcmp(mount->mount_point, "/") ? strlen(mount->mount_point) : 0;
	const char *rel, *unused;
	char *slash;

	if (strlen(resolved) >= sizeof(subvol))
		return NULL;
	strcpy(subvol, resolved);

	/* Walk up to the top of the snapshot that holds the path */
	do {
		if ((slash = strrchr(subvol, '/')) == NULL || (size_t) (slash - subvol) <= floor)
			return NULL;
		*slash = '\0';
	} while (!ops->is_subvolume_root(subvol));

	/* The path below the snapshot, as seen in the running system */
	rel = resolved + strlen(subvol);
	cover = mount_entry_lookup(entries, count, rel, false, &unused);
	if (cover == NULL || !cover->is_btrfs)
		return NULL;

	if (snprintf(stub, sizeof(stub), "%s%s", subvol, cover->mount_point) >= (int) sizeof(stub)
	 || !ops->is_empty_subvolume_stub(stub))
		return NULL;

	memmove(resolved, rel, strlen(rel) + 1);
	return cover;
}

bool
btrfs_resolve_event_path(const char *path, FILE *mountinfo, const btrfs_fs_ops_t *ops,
		char *resolved, size_t resolved_size,
		char *redirect_mount, size_t redirect_size)
{
	const struct mount_entry *mount, *cover;
	struct mount_entry *entries;
	const char *rest;
	size_t count;
	bool ok = false;

	redirect_mount[0] = '\0';
	if (path[0] != '/' || path_has_dotdot(path))
		return false;

	entries = mount_entries_read(mountinfo, &count);
	mount = mount_entry_lookup(entries, count, path, true, &rest);
	if (mount == NULL || !path_join(resolved, resolved_size, mount->mount_point, rest))
		goto out;

	if (ops->exists(resolved)) {
		/* The path may lead through another mount placed on top */
		cover = mount_entry_lookup(entries, count, resolved, false, &rest);
		if (cover == NULL || !cover->is_btrfs)
			goto out;
		if (cover != mount)
			snprintf(redirect_mount, redirect_size, "%s", cover->mount_point);
		ok = true;
	} else if ((cover = nested_subvolume_path(entries, count, mount, ops, resolved)) != NULL) {
		snprintf(redirect_mount, redirect_size, "%s", cover->mount_point);
		ok = true;
	}

out:
	mount_entries_free(entries, count);
	return ok;
}

static bool
system_exists(const char *path)
{
	return access(path, F_OK) == 0;
}

static bool
btrfs_dir_has_inode(const char *path, ino_t ino)
{
	struct statfs sfs;
	struct stat stb;

	return stat(path, &stb) == 0 && S_ISDIR(stb.st_mode) && stb.st_ino == ino
	    && statfs(path, &sfs) == 0 && sfs.f_type == BTRFS_SUPER_MAGIC;
}

static bool
system_is_subvolume_root(const char *path)
{
	return btrfs_dir_has_inode(path, BTRFS_FIRST_FREE_OBJECTID);
}

static bool
system_is_empty_subvolume_stub(const char *path)
{
	return btrfs_dir_has_inode(path, BTRFS_EMPTY_SUBVOL_DIR_OBJECTID);
}

const btrfs_fs_ops_t btrfs_system_fs_ops = {
	.exists			= system_exists,
	.is_subvolume_root	= system_is_subvolume_root,
	.is_empty_subvolume_stub = system_is_empty_subvolume_stub,
};
