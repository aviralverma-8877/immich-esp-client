/*----------------------------------------------*/
/* TJpgDec System Configurations R0.03          */
/*----------------------------------------------*/

#define	JD_SZBUF		1024
/* Specifies size of stream input buffer */
/* Immich Frame: 1024 rather than 512. Each refill is one call into the HTTP
/  stream, so this halves the calls, and it also bounds the largest header
/  segment tjpgd accepts: a single DHT segment holding three pairs of Huffman
/  tables (common in Immich previews) can exceed 512 bytes. Costs 512 bytes
/  of the static workspace (see jpeg_stream.cpp). */

#define JD_FORMAT		1
/* Specifies output pixel format.
/  0: RGB888 (24-bit/pix)
/  1: RGB565 (16-bit/pix)
/  2: Grayscale (8-bit/pix)
*/

#define	JD_USE_SCALE	1
/* Switches output descaling feature.
/  0: Disable
/  1: Enable
*/

#define JD_TBLCLIP		0
/* Immich Frame: left off. On the ESP32 the clip compiles to two min/max
/  instructions, while the table would be read from flash through the cache. */
/* Use table conversion for saturation arithmetic. A bit faster, but increases 1 KB of code size.
/  0: Disable
/  1: Enable
*/

#if defined(BOARD_E32R35T)
#define JD_FASTDECODE	2
#else
#define JD_FASTDECODE	1
#endif
/* Immich Frame: level 2 on the E32R35T only. Its Huffman lookup tables make
/  the bit-by-bit code search (the bulk of decoding a 300-500 KB preview)
/  mostly a single table read, for about 9 KB more static RAM (1 KB + 2 KB
/  per pair of tables, three pairs in Immich previews). That board has no
/  frame buffer and RAM to spare. The RJ9 Adapter keeps level 1: there those
/  9 KB would come out of the heap its 150 KB transition buffer and an HTTPS
/  session have to share. */
/* Optimization level
/  0: Basic optimization. Suitable for 8/16-bit MCUs.
/     Workspace of 3100 bytes needed.
/  1: + 32-bit barrel shifter. Suitable for 32-bit MCUs.
/     Workspace of 3480 bytes needed.
/  2: + Table conversion for huffman decoding (wants 6 << HUFF_BIT bytes of RAM).
/     Workspace of 9644 bytes needed.
*/

// Do not change this, it is the minimum size in bytes of the workspace needed by the decoder
#if JD_FASTDECODE == 0
 #define TJPGD_WORKSPACE_SIZE 3100
#elif JD_FASTDECODE == 1
 #define TJPGD_WORKSPACE_SIZE 3500
#elif JD_FASTDECODE == 2
 #define TJPGD_WORKSPACE_SIZE (3500 + 6144)
#endif