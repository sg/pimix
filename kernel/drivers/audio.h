#ifndef PIMIX_DRIVERS_AUDIO_H
#define PIMIX_DRIVERS_AUDIO_H

// Adds /dev/audio: samples written to it are played on the PicoCalc's speakers and headphone
// socket.
int audio_init(void);

#endif
