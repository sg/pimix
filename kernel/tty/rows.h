#ifndef PIMIX_TTY_ROWS_H
#define PIMIX_TTY_ROWS_H

// Where the rows that have left the top of the terminals are kept: in the pool on a board where
// that is large, and otherwise in the mainboard's PSRAM, which has them only while something
// has /dev/ram0 open or mounted.

#define ROWS_KEPT  1024u
#define ROWS_BYTES 128u

// Whether terminal n has a place for its rows, which this makes if it can. It may allocate.
int rows_ready(unsigned n);
// Whether rows that were kept can be read. An interrupt may ask.
int rows_there(void);
// Keeps a row of terminal n as its number at, below ROWS_KEPT.
int rows_put(unsigned n, unsigned at, const void *row);
// Returns the row, in buffer or where it is kept, or NULL if it cannot be read.
const void *rows_get(unsigned n, unsigned at, void *buffer);

#endif
