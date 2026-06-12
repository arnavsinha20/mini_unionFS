# Mini-UnionFS Design Document

## Overview

Mini-UnionFS is a simplified Union Filesystem implemented in userspace using FUSE
(Filesystem in Userspace). It merges two directories — a read-only `lower_dir` and a
read-write `upper_dir` — into a single unified virtual mount point, mirroring the
copy-on-write layer model used by Docker and similar container runtimes.

---

## 1. Architecture

### 1.1 Directory Roles

| Directory   | Role                                                          |
|-------------|---------------------------------------------------------------|
| `lower_dir` | Read-only base layer. Files here are never modified directly. |
| `upper_dir` | Read-write container layer. All mutations are applied here.   |
| `mount_dir` | The unified virtual view exposed to the user.                 |

### 1.2 Global State

A single `struct unionfs_state` is allocated on startup and threaded through FUSE via
`private_data`. It stores the absolute (resolved) paths to `lower_dir` and `upper_dir`.
The `STATE` macro retrieves this from `fuse_get_context()->private_data` inside every
callback, avoiding the need for global variables.

```c
struct unionfs_state {
    char lower_dir[PATH_MAX];
    char upper_dir[PATH_MAX];
};
```

---

## 2. Core Data Structures

### 2.1 Path Buffers
All path manipulation uses fixed-size `char[PATH_MAX]` buffers on the stack. This avoids
dynamic allocation inside FUSE callbacks and keeps the code simple and safe.

### 2.2 Seen-Name Array (readdir)
`unionfs_readdir` maintains a `char seen[4096][NAME_MAX+1]` array on the stack to track
which filenames have already been emitted. This prevents duplicate entries when both
`upper_dir` and `lower_dir` contain the same filename. The upper-dir pass runs first, so
upper always wins.

### 2.3 Whiteout Files
Deletion of a `lower_dir` file is represented by a zero-byte marker file in `upper_dir`
named `.wh.<original_filename>`. For example, deleting `/config.txt` creates
`upper_dir/.wh.config.txt`. This convention matches the OverlayFS and AUFS whiteout
standard.

---

## 3. Key Algorithms

### 3.1 Path Resolution (`resolve_path`)

Every FUSE callback that needs to locate a file calls `resolve_path`, which implements:

```
1. Compute wh_path = upper_dir + dir(path) + "/.wh." + filename(path)
2. If lstat(wh_path) succeeds  → return -ENOENT  (file is deleted)
3. If lstat(upper_path) succeeds → resolved = upper_path  (upper wins)
4. If lstat(lower_path) succeeds → resolved = lower_path  (fall through)
5. Otherwise                     → return -ENOENT
```

This single function encodes all three semantic rules of the union filesystem: whiteout
hiding, upper-layer precedence, and lower-layer fallback.

### 3.2 Copy-on-Write (`copy_to_upper`)

Triggered in `unionfs_open` (write mode) and `unionfs_truncate` when the file exists
only in `lower_dir`:

```
1. Ensure the parent directory exists in upper_dir (mkdir -p).
2. cp -p lower_path upper_path   (preserves permissions/timestamps)
3. The subsequent write operates on the upper_dir copy.
4. lower_dir is never touched.
```

Using `system("cp -p ...")` is deliberately simple and correct for this project scope.

### 3.3 Whiteout Creation (`unionfs_unlink`)

```
Case A — file in upper_dir:
    unlink(upper_path)
    if also exists in lower_dir → create wh_path (so lower copy stays hidden)

Case B — file only in lower_dir:
    ensure_upper_dir_exists(path)
    create wh_path (empty file) → lower copy now hidden from readdir + getattr
```

### 3.4 Merged Directory Listing (`unionfs_readdir`)

```
Pass 1: iterate upper_dir
    → skip "." ".." and ".wh.*" entries
    → add all other entries to seen[] and filler

Pass 2: iterate lower_dir
    → skip "." ".."
    → skip if wh marker exists in upper_dir
    → skip if already in seen[]
    → add remaining entries to filler
```

---

## 4. FUSE Operations Implemented

| Callback            | Behaviour                                                      |
|---------------------|----------------------------------------------------------------|
| `getattr`           | resolve → lstat on real path                                   |
| `readdir`           | two-pass merge (upper wins, whiteouts hidden)                  |
| `open`              | detect write mode → trigger CoW if file lives in lower_dir     |
| `read`              | resolve → pread from real file                                 |
| `write`             | always writes to upper_dir path                                |
| `create`            | creates new file in upper_dir                                  |
| `unlink`            | direct delete (upper) or whiteout (lower)                      |
| `mkdir`             | creates directory in upper_dir                                 |
| `rmdir`             | removes directory from upper_dir                               |
| `truncate`          | CoW if needed → truncate upper_dir file                        |

---

## 5. Edge Case Handling

| Edge Case                              | Handling                                                         |
|----------------------------------------|------------------------------------------------------------------|
| File in both upper and lower           | upper always wins in resolve_path and readdir                    |
| Delete a CoW-promoted file             | unlink upper copy; whiteout created since lower copy still exists|
| Delete a file that doesn't exist       | resolve_path returns -ENOENT before unlink is attempted          |
| Write to non-existent file             | create (O_CREAT) goes to upper_dir via unionfs_create            |
| Subdirectory not yet in upper_dir      | ensure_upper_dir_exists runs mkdir -p before any write/create    |
| Whiteout file visible in readdir       | .wh.* prefix check in Pass 1 of readdir hides them              |
| Concurrent access                      | FUSE launched with -s (single-threaded); no locking needed       |
| Relative vs absolute paths             | realpath() in main() ensures lower/upper are always absolute     |

---

## 6. Build & Run

```bash
# Install dependencies (Ubuntu 22.04)
sudo apt-get install -y libfuse-dev fuse gcc make

# Build
make

# Run
./mini_unionfs <lower_dir> <upper_dir> <mount_dir>

# Unmount
fusermount -u <mount_dir>

# Test
chmod +x test_unionfs.sh
./test_unionfs.sh
```
