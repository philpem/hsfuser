#ifndef HSFUSER_PROBEMODE_H
#define HSFUSER_PROBEMODE_H

/*
 * `hsfuser probe <audio_fd> [file.wav]`  -- play the stimulus down a
 *     socket_frame path, record TX and RX, print the report.
 * `hsfuser probe-file <file.wav>`        -- the same report, from a recording.
 *
 * PROBE_CLOCK_S lengthens the clock-offset run, which is the only measurement
 * that improves with time; PROBE_LEVEL sets the stimulus amplitude; PROBE_JSON
 * additionally emits the machine-readable record.
 */
int probemode_run(int audio_fd, const char *wavpath);
int probemode_offline(const char *wavpath);

#endif
