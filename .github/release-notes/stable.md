## Loquat 3.0.0

### Backup metadata & labels

- **Backup metadata sidecars:** Save and mod backups now write a JSON sidecar (`<backup>.zip.json`) next to each ZIP with metadata (`action`, `label`, `note`, `title_id`, `profile_id`, `save_type`, `source_path`, `pinned`, `known_good`, `created_ms`).
- **Automatic metadata on backup creation:** New backups are tagged with action/context, including Save Bank/manual backups, auto save backups before launch, pre-restore / pre-import / pre-migrate save backups, and mod manual / pre-restore / pre-install backups.
- **Save Bank labels & notes:** Added Rename/Label and Note actions for backup slots.
- **Pinned / known-good markers:** Added Pin/Unpin and Known Good actions for backup slots; pinned backups are sorted first.
- **Richer backup details:** Save Bank now shows backup label (when set), action, profile/save type, created time, size, pinned/known-good status, and notes.
- **Metadata-aware cleanup:** Deleting a backup from Save Bank now removes both the ZIP and its metadata sidecar.
- **Backward compatibility:** Existing backups without metadata sidecars still appear in Save Bank (filename/modified-time fallback).
