Firmware **v1.15** for the LilyGO **T-Beam Supreme** with the u-blox **MAX-M10S**
GPS tightens parked-trip handling when the car stays powered in a garage or
other poor-sky spot. While a trip is waiting out its five-minute stop timer,
the tracker now requires the same stricter GPS accuracy used to start a trip
before resuming, and holds fixes above 2 mph until three consecutive good
moving fixes confirm you are driving again. If the trip ends or noise breaks
the run, those held fixes are discarded instead of being written to the trip
file, so GPS bounce while parked no longer extends the stop timer or adds
false miles on the server. Stopped fixes still record as before, and real
resumes keep every moving point. At boot, the charge-temperature guard also
now logs `Charge guard: using die only.` when the board-air sensor is missing
from power-on, matching the line it already logs if that sensor drops out
later. No server update is needed.
