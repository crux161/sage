# Format notes

This document describes the layouts `rpf9-audio` understands. Format names are
generic (`RPF9`, `AWC`, `ADAT`) and no game files are included. Fields marked
*observed* were inferred from multiple containers; fields marked *unknown* are
not interpreted.

## RPF9 archive

`scan` and `extract` look for 4 KiB-aligned headers beginning with the ASCII
bytes `9FPR` (`39 46 50 52`). All integers are little-endian.

| Offset | Size | Field |
| ---: | ---: | --- |
| `0x00` | 4 | magic `9FPR` |
| `0x04` | 4 | header length, including record tables |
| `0x08` | 4 | split offset: end of the first record table |
| `0x0C` | 4 | trailer size |
| `0x10` | 8 | archive id |
| `0x20` | 4 | version |
| `0x24` | 4 | declared file count |
| `0x28` | 4 | hash/key field (not used for decryption) |
| `0x2C` | 4 | flags |

Both record tables begin at `0x40` and contain 16-byte records. In retail
archives the record contents are normally encrypted. This tool does **not**
decrypt them and does not derive keys. Instead it:

1. Finds aligned headers and validates their lengths and table alignment.
2. Carves recognizable payloads inside the archive body.
3. Estimates the body/trailer extent from the last non-zero byte, excluding
   carved media and structure.
4. Optionally reports uncovered non-zero spans as unknown `.bin` blobs.

Consequences: carving is signature-based, so unknown formats are missed, and a
false positive is possible. `index.tsv`/`index.json` and `list-awc` are the
validation tools.

## AWC / ADAT container

An AWC starts with `ADAT` and a small header. The canonical layout is:

```text
"ADAT"                              4 bytes
flags                               u32
stream_count                        u32
header_length                       u32
[u32 word]                          if flags & 0x00400000
[u16 first_chunk per stream]        if flags & 0x00010000
[u32 * (stream_count + 1)]          if flags & 0x00200000
[u32 stream_id:29 | count:3] * n    stream table
[u64 chunk records] * total_chunks  chunk table
chunk payloads
```

`header_length` includes the stream and chunk tables. The parser requires the
chunk table to end exactly at `header_length` and every chunk to lie inside the
buffer. A tolerant mode used by the CLI keeps reading headers after a damaged
chunk record, but chunk access is still bounds-checked.

### Known flag values

| Flags | Optional tables |
| --- | --- |
| `0xFF020001` | none |
| `0xFF210001` | first-tag table + extra table |
| `0xFF250001` | first-tag table + extra table + multi-channel/music bit |
| `0xFF610001` | word + first-tag table + extra table + multi-channel/music bit |

Relevant bits:

| Bit | Meaning |
| ---: | --- |
| `0x00010000` | per-stream first-chunk index table (`u16`) |
| `0x00020000` | seen in some flags; no extra table observed |
| `0x00040000` | multi-channel/music marker |
| `0x00200000` | `stream_count + 1` extra `u32` values |
| `0x00400000` | one leading `u32` word |
| `0x01000000` | seen in known flag values; not otherwise interpreted |

First-chunk values are cumulative: stream *i*'s value equals the sum of the
chunk counts of all earlier streams. The parser validates this. If a
multi-channel file does not match the canonical layout, a few plausible extra
table sizes are tried, but only if the resulting table ends exactly at
`header_length`.

### Chunk records

Each 8-byte record is:

```text
bits 63..56  type byte (low byte of a joaat of the chunk name)
bits 55..28  size  (28 bits)
bits 27..0   offset relative to the AWC start (28 bits)
```

Chunk type names used by the tool are *observed/inferred*, not normative:

| Type | Name |
| ---: | --- |
| `0x55` | data |
| `0x76` / `0xFA` | format |
| `0x48` | stream format (multi-channel) |
| `0x36` | peak |
| `0xA3` | seek table |
| `0x5C` | animation |
| `0xB2` | metadata |
| `0xBD` | markers |

### Format chunks

The single-channel format chunk is at least 20 bytes:

| Offset | Size | Field |
| ---: | ---: | --- |
| `0x00` | 4 | sample count |
| `0x04` | 4 | loop point |
| `0x08` | 2 | sample rate |
| `0x0A` | 2 | headroom |
| `0x0C` | 2 | loop begin |
| `0x0E` | 2 | loop end |
| `0x10` | 2 | play end |
| `0x12` | 1 | play begin |
| `0x13` | 1 | codec |
| `0x14` | 4 | peak (optional) |
| `0x1C` | 4 | extra field, used as Opus pre-skip when small (optional) |

The stream-format chunk (`0x48`) starts with `blocks:u32`, `block_size:u32`,
`channel_count:u32`, followed by 16-byte channel entries. The parser reads a
channel id, sample count, rate (offset 10), and codec byte (offset 12).

## Opus packet framing

### 2 KiB blocks (single-channel)

The data chunk is a sequence of independent 2 KiB blocks. Each block holds:

```text
u16 length | Opus packet | zero padding
```

Multiple packets may follow each other in one block. A zero length or a length
that would cross the block ends that block. This is
`rpf9_audio.awc.iter_packets`.

### 512 KiB music blocks

Multi-channel/music data uses 512 KiB (`0x80000`) blocks. Each block starts with
an opaque per-block header and divides the audio area into 2 KiB (`0x800`)
sub-blocks:

```text
block:
  [opaque header: 0x800 / 0x1000 / 0x2000 / 0x4000 bytes, layout unknown]
  sub-block 0: u16 length | packet | zero padding
  sub-block 1: u16 length | packet | zero padding
  ...
```

The header size is not stored in the container in the layouts examined. The
tool tries `0x800`, `0x1000`, `0x2000`, and `0x4000`, counts valid packets in the
first two blocks, and chooses the largest yield. Ties go to the larger header,
which is conservative when a shorter header only finds the same packets after
skipping zeros. `--block-header` overrides detection.

The packet scanner advances to the next 2 KiB boundary when it sees zero
padding, an implausible length (above 1500), or an overrun. It does not read
past the last (possibly short) block and never emits a partial packet.

A single decoder instance consumes packets in file order, so state continues
across block boundaries. This is why decoding is single-threaded.

## Ogg Opus remux

`remux` synthesizes only the two mandatory headers:

1. `OpusHead` version 1, channel count 1 or 2, pre-skip, input rate, gain 0,
   mapping family 0.
2. `OpusTags` with the vendor string and optional comments.

Every audio packet is copied verbatim. Pages use Ogg CRC-32 (polynomial
`0x04C11DB7`, initial value 0, no reflection, no final XOR) and standard lacing
(255-byte segments; a final segment below 255 or a zero segment ends a packet).
Granule positions are 48 kHz sample counts plus pre-skip; continuation pages use
`0xFFFFFFFFFFFFFFFF`. The last page is patched with the end-of-stream flag and a
fresh CRC when the writer closes.

Cover art is a base64-encoded FLAC picture block in a
`METADATA_BLOCK_PICTURE=` comment. PNG, JPEG, GIF, and WebP dimensions are read
when cheaply available; unknown types use `application/octet-stream` and zero
dimensions.

## Confidence and unknowns

- **High confidence:** RPF9 header field offsets and alignment; AWC magic, flags,
  header length, stream/chunk tables, cumulative first tags; 2 KiB framing;
  Ogg page/CRC layout.
- **Medium confidence:** 512 KiB block size and the four candidate header sizes;
  the 2 KiB sub-block layout; the `0x55`/`0x76`/`0x48` chunk meanings.
- **Low confidence / inferred:** other chunk type names (from low byte hashes);
  the use of the optional 32-bit format field as pre-skip; the exact meaning of
  some flag bits.
- **Unknown:** contents of the per-block music header, encrypted RPF9 record
  tables, encryption/key handling, multi-channel mapping beyond stereo, and
  codecs other than Opus. None of these are guessed at silently; unsupported
  streams are reported or skipped with a message.
