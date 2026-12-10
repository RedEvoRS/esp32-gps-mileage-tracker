Firmware **v1.14** for the LilyGO **T-Beam Supreme** with the u-blox **MAX-M10S**
GPS fixes two diagnostics reports. After a microSD card stops answering and
the tracker switches to internal flash, a successful shutdown seal no longer
prints a misleading warning about possible lost records. Failures on usable
storage and records still queued in memory continue to warn.
When diagnostics uploads recover, the tracker uses the remaining upload time
to send one additional check-in and clear the recovered upload fault in Device
health. It still gives queued trips priority and uses the existing ten-second
limit and retry delays. No server update is needed.
