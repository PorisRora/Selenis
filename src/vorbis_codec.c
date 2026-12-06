// SPDX-License-Identifier: GPL-3.0-or-later
// stb_vorbis 1.22 (see third_party/stb_vorbis/LICENSE). Keep its source
// unchanged; this bounded open uses its setup before the first packet is read.
#include "stb_vorbis.c"

stb_vorbis *selenis_open_bounded_vorbis(const unsigned char *bytes, int length,
                                   int *error_code, const stb_vorbis_alloc *arena)
{
    stb_vorbis setup, *decoder;
    int i;
    vorbis_init(&setup, arena);
    setup.stream_start = setup.stream = (uint8 *)bytes;
    setup.stream_end = setup.stream + length;
    setup.stream_len = length;
    if (!start_decoder(&setup)) goto failed;
    if (setup.channels != 1 && setup.channels != 2) {
        setup.error = VORBIS_feature_not_supported;
        goto failed;
    }
    decoder = vorbis_alloc(&setup);
    if (!decoder) { setup.error = VORBIS_outofmem; goto failed; }
    // decode_residue(rtype=2) classifies the interleaved block, twice the
    // number of spectral bins used in 1.22's initial scratch estimate.
    for (i=0; i<setup.residue_count; ++i) {
        const Residue *r = &setup.residue_config[i];
        const unsigned int bins = setup.residue_types[i]==2 ? setup.blocksize_1 : setup.blocksize_1/2;
        const unsigned int begin = r->begin < bins ? r->begin : bins;
        const unsigned int end = r->end < bins ? r->end : bins;
        if (end < begin) { setup.error = VORBIS_invalid_setup; goto failed; }
        const size_t partitions = (end-begin)/r->part_size;
#ifdef STB_VORBIS_DIVIDES_IN_RESIDUE
        const size_t item = sizeof(int);
#else
        const size_t item = sizeof(uint8 *);
#endif
        const size_t scratch = (array_size_required(setup.channels, partitions*item)+7u) & ~(size_t)7;
        if (scratch > setup.temp_memory_required) setup.temp_memory_required = (unsigned int)scratch;
    }
    if (setup.temp_memory_required > (unsigned int)(setup.temp_offset-setup.setup_offset)) {
        setup.error = VORBIS_outofmem;
        goto failed;
    }
    *decoder = setup;
    if (!vorbis_pump_first_frame(decoder) || decoder->error != VORBIS__no_error) {
        *error_code = decoder->error ? decoder->error : VORBIS_invalid_stream;
        stb_vorbis_close(decoder);
        return NULL;
    }
    *error_code = VORBIS__no_error;
    return decoder;
failed:
    *error_code = setup.error;
    vorbis_deinit(&setup);
    return NULL;
}
