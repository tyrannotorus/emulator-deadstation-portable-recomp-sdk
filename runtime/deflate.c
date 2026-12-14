/* sceDeflateDecompress and zlib's Adler-32 natively, for a game that carries its own copies (a module's patch runs these in
 * their place: the translated decoder decodes its Huffman codes a bit at a time). miniz does the work (libchdr's copy, built
 * into the runtime). */
#include "recomp.h"

#include <stdio.h>
#include <stdlib.h>

#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_DEFLATE_APIS
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#include "libchdr/deps/miniz-3.1.2/miniz.h"

#define DEFLATE_ERR_SIZE 0x80000104u   /* the output does not fit */
#define DEFLATE_ERR_FORMAT 0x80000108u /* not a valid stream */

/* The raw DEFLATE stream at guest src inflated to [dst, dst + size): the bytes written, with the address after the stream in
 * guest *next when next is not 0, or one of the errors above (what was inflated before it stays written, as the PSP's does). */
uint32_t sr_deflate_decompress(uint32_t dst, uint32_t size, uint32_t src, uint32_t next)
{
	if (!sr_inrange_n(src, 1u) || !sr_inrange_n(dst, size)) {
		fprintf(stderr, "deflate: a stream from 0x%08x to 0x%08x (%u bytes) outside guest memory\n", src, dst, size);
		return DEFLATE_ERR_FORMAT;
	}
	/* the stream ends itself: it is given every byte from src on that is contiguous in host memory (in main RAM, the rest of
	 * it), in one call, so tinfl's count of bytes taken is exact */
	const uint32_t in_n = sr_guest_host_run(src, 0x0c000000u - (uint32_t)SR_PHYS(src));
	sr_guest_vram_read_prepare_bytes(src, in_n);
	/* the output straight into guest memory when contiguous there, else staged and copied through the VRAM mirrors */
	const int direct = sr_guest_host_run(dst, size) == size;
	tinfl_decompressor *d = (tinfl_decompressor *)malloc(sizeof *d);
	uint8_t *out = direct ? (uint8_t *)SR_HOST(dst) : (uint8_t *)malloc(size ? size : 1u);
	if (!d || !out) {
		fprintf(stderr, "deflate: no memory to inflate the stream at 0x%08x\n", src);
		free(d);
		if (!direct) free(out);
		return DEFLATE_ERR_SIZE;
	}
	if (direct) sr_guest_vram_write_prepare_bytes(dst, size);
	tinfl_init(d);
	size_t in_used = in_n, out_used = size;
	const tinfl_status st = tinfl_decompress(d, (const mz_uint8 *)SR_HOST(src), &in_used, out, out, &out_used,
	                                         TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
	if (direct) sr_guest_vram_write_commit_bytes(dst, (uint32_t)out_used);
	else sr_guest_copy_out(dst, out, (uint32_t)out_used), free(out);
	free(d);
	if (st == TINFL_STATUS_DONE) {
		if (next) MEM_W32(next, src + (uint32_t)in_used);
		return (uint32_t)out_used;
	}
	const uint32_t err = st == TINFL_STATUS_HAS_MORE_OUTPUT ? DEFLATE_ERR_SIZE : DEFLATE_ERR_FORMAT;
	fprintf(stderr, "deflate: the stream at 0x%08x was not inflated (tinfl %d after %zu of %u bytes): 0x%08x\n", src, (int)st,
	        out_used, size, err);
	return err;
}

/* zlib's adler32(adler, buf, len) over guest [buf, buf + len) */
uint32_t sr_adler32(uint32_t adler, uint32_t buf, uint32_t len)
{
	if (!sr_inrange_n(buf, len)) {
		fprintf(stderr, "adler32: 0x%08x (%u bytes) outside guest memory: not summed\n", buf, len);
		return adler;
	}
	while (len != 0u) {
		const uint32_t run = sr_guest_host_run(buf, len);
		sr_guest_vram_read_prepare_bytes(buf, run);
		adler = (uint32_t)mz_adler32(adler, (const unsigned char *)SR_HOST(buf), run);
		buf += run;
		len -= run;
	}
	return adler;
}
