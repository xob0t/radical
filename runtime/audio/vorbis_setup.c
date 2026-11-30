/* The Vorbis header packets of an encoder setup, without the encoder's analysis state.
 *
 * libvorbis's vorbis_analysis_headerout() packs the three headers from the vorbis_info that
 * vorbis_encode_init_vbr() filled in. It needs a dsp state only to own the packets' memory; making
 * one with vorbis_analysis_init() builds the encoder's transforms, envelope and psychoacoustic tables
 * as well, which the packing never reads. On a PS Vita at 444 MHz that cost 92-96 ms per setup
 * (t2d-radical docs/vita.md). Built with libvorbis's own sources (audio.cmake), which define
 * private_state. Portable C. */
#include <stdlib.h>
#include <string.h>

#include <vorbis/codec.h>

#include "codec_internal.h"

#include "vorbis_setup.h"

static int copy_packet(const ogg_packet* p, unsigned char** out, long* bytes) {
    *out = (unsigned char*)malloc((size_t)p->bytes);
    if (!*out) return 0;
    memcpy(*out, p->packet, (size_t)p->bytes);
    *bytes = p->bytes;
    return 1;
}

int radical_vorbis_headers(vorbis_info* vi, RadicalVorbisHeaders* out) {
    vorbis_dsp_state v;
    private_state b;
    vorbis_comment vc;
    ogg_packet id, comment, setup;
    int ok;
    memset(out, 0, sizeof *out);
    memset(&v, 0, sizeof v);
    memset(&b, 0, sizeof b);
    v.vi = vi;
    v.backend_state = &b;
    vorbis_comment_init(&vc);
    ok = vorbis_analysis_headerout(&v, &vc, &id, &comment, &setup) == 0 &&
         copy_packet(&id, &out->ident, &out->ident_bytes) && copy_packet(&comment, &out->comment, &out->comment_bytes) &&
         copy_packet(&setup, &out->setup, &out->setup_bytes);
    free(b.header);
    free(b.header1);
    free(b.header2);
    vorbis_comment_clear(&vc);
    if (!ok) radical_vorbis_headers_free(out);
    return ok;
}

void radical_vorbis_headers_free(RadicalVorbisHeaders* h) {
    free(h->ident);
    free(h->comment);
    free(h->setup);
    memset(h, 0, sizeof *h);
}
