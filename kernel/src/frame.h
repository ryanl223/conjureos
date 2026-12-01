#pragma once

// Call once per game frame, after presenting: keeps the devices serviced
// until the next 60 Hz tick is due, then returns.
void frame_wait(void);
