## Loquat 2.3.0 (Pre-release)

This pre-release focuses on **save data safety** features.

### Save safety

- **Save Bank (per game):** Added `Save Data > Save Bank...` to manage a game's save from one place (view current save location, backup slots, and quick actions).
- **Manual save backups:** Create timestamped save backup ZIPs per game (`Save Data > Backup Save...` / **Backup Now** in Save Bank), stored under `EdenDir/backups/saves/<TITLEID>/`.
- **Restore save backups:** Restore an existing backup slot or browse for a ZIP (`Save Data > Restore Save Backup...` / Save Bank). Loquat creates a `pre-restore` backup of the current save before restoring.
- **Save export/import:** Export save data to a ZIP or import a ZIP (`Save Data > Export Save...` / `Import Save...`, also available in Save Bank). Import creates a `pre-import` backup before replacing the current save.
- **Auto save backup before launch:** Loquat creates a best-effort `auto-...` save backup before starting a game.
- **Duplicate save to profile:** Copy the current save to another profile from Save Bank, with confirmation and a `pre-migrate` backup of the destination before overwrite.
- **Backup management basics:** Save Bank can open save/backups folders and delete selected backup slots.
