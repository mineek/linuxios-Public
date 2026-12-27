#include <stddef.h>
// Plays interleaved s16le stereo at 48 kHz. Blocks while the buffer is full.
size_t audio_write(const void *pcm, size_t size);
