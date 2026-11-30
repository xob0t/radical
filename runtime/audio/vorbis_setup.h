/* The Vorbis header packets of an encoder setup (vorbis_encode_init_vbr's vorbis_info), packed
 * without vorbis_analysis_init's encoder state: see vorbis_setup.c. */
#pragma once

#include <vorbis/codec.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RadicalVorbisHeaders {
    unsigned char *ident, *comment, *setup;  /* malloc'ed copies */
    long ident_bytes, comment_bytes, setup_bytes;
} RadicalVorbisHeaders;

/* 1 and the three packets, or 0 (nothing to free). */
int radical_vorbis_headers(vorbis_info* vi, RadicalVorbisHeaders* out);
void radical_vorbis_headers_free(RadicalVorbisHeaders* h);

#ifdef __cplusplus
}
#endif
