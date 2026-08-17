/*
 * config_site.h - our pjproject build configuration.
 *
 * Copied into third_party/pjproject/pjlib/include/pj/ by build-sip.sh, which is
 * where pjproject looks for it.
 *
 * THE POINT OF OWNING THIS FILE. Everything here exists because pjmedia is
 * built to make *speech* sound good, and several of its defaults are actively
 * harmful to a modem signal. docs/pjsip-backend.md records the audit of
 * d-modem that found them; this is the half of the fix that has to happen at
 * compile time rather than at runtime.
 *
 * Runtime settings live in src/hsfsip.c. Where a thing can be set either way,
 * it is set at runtime so it can be swept from the environment.
 */
#ifndef HSFSIP_CONFIG_SITE_H
#define HSFSIP_CONFIG_SITE_H

/*
 * No video, at all. We carry 8 kHz mono audio and nothing else, and the video
 * stack drags in a large dependency tree for no purpose. This also keeps the
 * build small, which matters -- the disk on this machine has already hit zero
 * once during this project.
 */
#define PJMEDIA_HAS_VIDEO                       0

/*
 * No sound device. The audio never touches a sound card: it arrives on a UNIX
 * socket from the modem and leaves the same way, and pjsua_set_null_snd_dev()
 * makes that explicit at runtime. Compiling the device backends out as well
 * removes any possibility of ALSA or PortAudio inserting its own resampling,
 * buffering or automatic gain control into the path.
 */
#define PJMEDIA_AUDIO_DEV_HAS_PORTAUDIO         0
#define PJMEDIA_AUDIO_DEV_HAS_ALSA              0
#define PJMEDIA_AUDIO_DEV_HAS_OSS               0
#define PJMEDIA_AUDIO_DEV_HAS_WMME              0
#define PJMEDIA_AUDIO_DEV_HAS_NULL_AUDIO        1

/*
 * No acoustic echo canceller. A hybrid's echo is something we want to MEASURE
 * (docs/bench-matrix.md), not something we want silently removed before the
 * modem sees it -- and V.34 carries its own echo canceller anyway. Speex's AEC
 * is a speech-tuned adaptive filter that would fight it.
 */
#define PJMEDIA_HAS_SPEEX_AEC                   0
#define PJMEDIA_HAS_WEBRTC_AEC                  0

/*
 * G.711 only.
 *
 * A compressing codec destroys a modem signal outright -- they model the vocal
 * tract, and V.34 is not a voice. G.711 is the only thing on a PSTN gateway
 * that passes the waveform, and it is what we have modelled and measured
 * (docs/channel-results.md section 1: A-law costs nothing).
 *
 * Disabling the others here as well as deprioritising them at runtime means a
 * misconfiguration cannot quietly negotiate one: if it is not compiled in, it
 * cannot appear in an SDP offer at all.
 */
#define PJMEDIA_HAS_G711_CODEC                  1
#define PJMEDIA_HAS_SPEEX_CODEC                 0
#define PJMEDIA_HAS_ILBC_CODEC                  0
#define PJMEDIA_HAS_GSM_CODEC                   0
#define PJMEDIA_HAS_G722_CODEC                  0
#define PJMEDIA_HAS_G7221_CODEC                 0
#define PJMEDIA_HAS_L16_CODEC                   0
#define PJMEDIA_HAS_OPENCORE_AMRNB_CODEC        0
#define PJMEDIA_HAS_OPENCORE_AMRWB_CODEC        0
#define PJMEDIA_HAS_SILK_CODEC                  0
#define PJMEDIA_HAS_OPUS_CODEC                  0
#define PJMEDIA_HAS_BCG729                      0

/*
 * Everything runs at 8 kHz.
 *
 * pjsua's default clock rate is 16000, which puts a resampler between the
 * 8 kHz codec and the conference bridge -- on every frame, in both directions,
 * for no reason. The audit found d-modem overriding this correctly at runtime;
 * setting it here too means the default is right even if that runtime line is
 * ever lost.
 */
#define PJSUA_DEFAULT_CLOCK_RATE                8000
#define PJMEDIA_PIA_SRATE_DEFAULT               8000

/*
 * Keep the jitter buffer honest.
 *
 * PJMEDIA_JB_DEFAULT_INIT_DELAY is in frames. The runtime settings in
 * hsfsip.c are what actually govern (and can be swept from the environment);
 * this is only a sane floor.
 */
#define PJMEDIA_SOUND_BUFFER_COUNT              4

/*
 * Do not let the stream invent audio to fill a gap.
 *
 * PLC synthesises plausible speech over a lost packet. For a modem that is
 * worse than the silence it replaces: silence is a known impairment the
 * receiver can ride through (section 4 measures ~0.5% loss as free), whereas
 * fabricated waveform is a signal that says something untrue. Also disabled
 * per-codec at runtime, which is the check that actually matters --
 * pjmedia/stream.c gates the PLC call on codec_param.setting.plc.
 */
#define PJMEDIA_STREAM_ENABLE_KA                0

#endif /* HSFSIP_CONFIG_SITE_H */
