# Publishing staged files and directories

The [shared helper](../include/Container/utility/StagedPublication.h)
publishes one completed filesystem entry. Callers own staging, content
validation, cancellation, writer leases, receipts and recovery. Each move
changes the visibility of one name. Exporting several files still requires
a feature-specific commit protocol.

## What the caller chooses

Pass the private staging path and final path to `publication::publish`.
Use an ordinary closed file or directory on the destination filesystem.
Keep the stage private and the ancestor directories stable until the
operation returns. The implementation checks the staging entry itself.
It rejects symlinks, Windows reparse points and entries of the wrong kind.
It does not defend against someone replacing a trusted staging directory
or redirecting an ancestor during the call.

* **Mode::CreateNew** commits only if the destination is absent at the
  instant of publication. A racing creator wins or loses at that instant.
  An empty directory, dangling link or regular file already there blocks
  the operation.
* **Mode::Replace** moves a staged regular file over the destination entry.
  A destination symlink is replaced as an entry. Its target stays intact.
  A second hard link to the same staged file is rejected to avoid a
  successful rename that leaves both names.
* **Staging::Consume** transfers the staging name on success.
  **Staging::Retain** requests an additional hard link for exclusive
  publication of a regular file on POSIX. Keep the file immutable.
* **Durability::Visible** requests publication. **Durability::SyncParent**
  additionally requests a sync of the destination directory after commit.
  Flush required file contents and staged directories before committing.
  Callers that need the source directory synchronized must do that separately.

## Platform behavior

| Platform | Exclusive directory move | Exclusive regular file | Durability |
| --- | --- | --- | --- |
| Windows | `MoveFileExW` without replacement or copy | Same move, consume only | Write-through moves and explicit `FlushFileBuffers` for files. Explicit parent sync is unsupported. |
| Linux | `renameat2(RENAME_NOREPLACE)` | Exclusive rename or hard link | `fsync` for files and directories where supported |
| macOS | `renamex_np(RENAME_EXCL)` when available | Exclusive rename or hard link | `fsync` where supported |
| Other POSIX | Unsupported without an exclusive rename primitive | Hard link where supported | Filesystem dependent |

These are capabilities the helper requests. A particular filesystem can
decline them. Cross-device moves never fall back to copying and deleting.
On Windows, transient sharing, access or lock failures can retry at most
25 times with a 20 ms pause. Extended Windows paths are used only at
filesystem boundaries. Public paths and resource URIs retain their normal
spelling. A successful move alone does not promise survival of a power
failure or a storage device that ignores flush requests.

## Handling a result

Check `status`, `published()`, `staged` and the system error before
cleaning up. Never delete an output by name merely because an operation
reported an error.

| Status | Visibility and next action |
| --- | --- |
| Published | Commit succeeded. Remove a retained private link when finished. |
| Conflict | No commit. Preserve the existing destination. |
| Unsupported | No commit. Choose a filesystem supporting the required guarantees. |
| Failed | No commit. Inspect the error and the staging ownership flag. |
| DurabilityFailed | The new entry became visible but its parent sync failed. Inspect the committed state before retrying. |
| CleanupFailed | The new entry became visible and the old hard link remains. Retire only the private staging link. |

If cleanup and sync both fail, the durability error takes precedence and
`staged` still reports the retained link.

## Commit order by feature

* **glTF** installs content-addressed binary dependencies before replacing
  the scene file. A competing winner is reused only after checking its
  type, size and every byte. Existing scene data survives a dependency conflict.
* **Capture batches** keep the batch writer lease and control lock.
  Flush sample data, the sample receipt and staged directory, create and
  flush required parents, then exclusively move the sample into place.
  Sync the destination parent on POSIX before advancing the checkpoint.
  A crash or sync error after the move can leave one extra sample.
  Resume verifies its receipt and fingerprints before reconciling progress.
* **Video exports** publish the movie first and its receipt last. If the
  receipt fails before publication, Windows uses the movie's retained
  delete handle. POSIX keeps the staged hard link, moves the public
  candidate to a private name exclusively and checks device and inode
  before unlinking it. A replacement that won the race is restored
  exclusively. If another writer blocks restoration, the error identifies
  the private recovery path. Without an exclusive move, rollback reports
  failure and leaves the public name alone.
* **Camera sessions** publish finalized segment media before its receipt.
  An interrupted or unreceipted segment remains visible to archive recovery
  as an incomplete tail. Counters and status advance after the receipt.
* **Review projects and BCF** keep their existing checkpoint and
  hash-bound companion protocols. The Windows replacement path shares the
  retry logic and preserves legacy backup-link rollback.

Run `ctest -L filesystem --output-on-failure` in a CPU build for publication
and fault tests. POSIX builds also exercise video rollback races. Desktop
coverage includes `gltf_scene_export_tests`, the installed capture client,
and the video export and camera session runtime regressions.
