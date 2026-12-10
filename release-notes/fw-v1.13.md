Firmware **v1.13** for the LilyGO **T-Beam Supreme** with the u-blox **MAX-M10S**
GPS updates the production status card to a two-column layout at power-on and
after a short POWER press, so you can tell boards apart at a glance. The left
column shows the tracker's configured `DEVICE_ID` (split onto two lines at the
first `-` or `_` and truncated with `...` when needed); the right column shows
satellites heard above `OK` or active fault codes. When more than two fault
codes are active, they take turns two at a time every 3 seconds without
extending the card timer. Error, USB-power and switching-off cards and the
debug page are unchanged. No server update is needed.
