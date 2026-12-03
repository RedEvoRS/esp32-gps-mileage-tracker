Firmware **v1.12** for the LilyGO **T-Beam Supreme** with the u-blox **MAX-M10S**
GPS ships updated PC flash helpers and documentation. The tracker firmware
behavior is unchanged. No server update is needed.
Both flash helpers (`flash.ps1` and `flash.sh`) validate the partition table
before setting up esptool or showing any flashing prompts. On the SSH download
path, server selection and authentication can prompt before the bundle arrives.
The helpers show the firmware version from `manifest.json` and the recognised
internal trip store size from `partitions.bin` before asking about first install.
First install accepts either supported table. The current table gives the
6.375 MiB store. The older table gives the 2.375 MiB store and triggers a warning
before the `ERASE` prompt. With a structurally valid but unrecognised table,
the helpers refuse first install and warn on app-only updates and cleanup.
Use a **normal build** to re-provision an already enrolled tracker. If that
build boots without the enrolled microSD card after erase-all, diagnostics stay
local and no revision state is written. Power off, insert the original card and
boot again to restore diagnostics. Use manual re-enrollment if the card is lost
or Device health still does not show a current snapshot after that boot.
