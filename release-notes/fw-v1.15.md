Firmware **v1.15** for the LilyGO **T-Beam Supreme** with the u-blox **MAX-M10S**
GPS filters parked-trip noise when the car stays powered in a garage or
other poor-sky spot. During the five-minute stop timer, fixes above 2 mph
are held until at least three consecutive moving fixes pass the in-trip
accuracy limits (1.0 m/s speed, 10 m position) and move at least 30 m from
the fixed stop anchor. This lets usable but degraded sky resume a drive
after a red light, while nearby parked wander leaves the original timer
running. On confirmation the held fixes are written in order, including
across trip-size splits. Stopped fixes still record as before.

A stopped or rejected fix, expiry, or power-off discards unconfirmed moving
fixes. The static buffer holds 64 fixes; if full it drops that run and starts
again at the current fix. Short drive-offs within 30 m, or moving runs that
break before confirmation, may be missed. At steady 5 / 10 / 20 mph the
30 m check takes about 13.4 / 6.7 / 3.4 seconds, subject to the three-fix
minimum and usable accuracy. Real multipath may exceed that radius despite
passing the accuracy limits; real-board garage validation remains needed.

At boot, the charge-temperature guard also logs `Charge guard: using die only.`
when the board-air sensor is missing from power-on, matching its existing
runtime fallback message. No server update is needed.
