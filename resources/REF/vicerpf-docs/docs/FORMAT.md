# RPF9 (GTA VI, Xbox Series 1.0.2.1)

Decoded from `game_scarlett_master.exe` (static analysis plus one run under VIctory that dumped the
TOC buffers the game parses; tool in `tools/rpfdump`). Addresses are virtual addresses at the image's
preferred base, `0x140000000`. No key material is stored here: `vicerpf` reads it from the user's
own executable.

## Header (0x40 bytes, plain)

| Offset | Type | Meaning |
|---|---|---|
| 0x00 | char[4] | `9FPR` |
| 0x04 | u32 | header + TOC + trailer size (what is read up front) |
| 0x08 | u32 | TOC end (start of the trailer) |
| 0x0C | u32 | length of the block after the last entry (below); the game does not read it. A multiple of 16, 0x30 to 0x1D2E0 over the 4,373 archives |
| 0x10 | u64 | archive id (compared by "9VFPR" link records) |
| 0x18 | u16, u16 | 0x7A00, section-A entry count (4 or 5) |
| 0x1C | u32 | section-B size (0x150 with chunks 1, 5, 6, 9) |
| 0x20 | u16 | column count |
| 0x22 | u16 | trailer column count (the last ones) |
| 0x24 | u32 | entry count |
| 0x28 | u32 | build metadata the game does not use (below): a class of archive by the entry types it holds, one of ten values |
| 0x2C | u8 | index width: 1, 2 or 4 bytes |
| 0x2D | u8 | bit 0: sections 16-aligned (always set) |
| 0x2E | u8 | TOC cipher: `>> 1` = descriptor (4: key 0x10000001, IV @0x1462FD470; 1: key 1, IV @0x1462FD460), bit 0 = A and B as one CBC stream |
| 0x30 | u32 | bytes of section B after the signature chunk (0x10 when only chunk 9 follows it): left out of the A+B stream, decrypted by the second one |

### Header +0x0C and +0x28

Neither is used by the game; both are covered by the signature like the rest of [0, 0x10) and
[0x18, TOC end).

- The archive code reads only the other fields. Opening (0x141FB2600) reads the first 16 bytes and uses
  +0x04 or +0x08 (by mode: the whole TOC, or up to the trailer, the trailer then read into its own
  buffer); the layout (0x14087AF70 -> 0x14087AFF0) reads +0x1A, +0x1C, +0x20, +0x22, +0x24, +0x2C and
  +0x2D; decryption (0x140A34890) +0x1A, +0x1C, +0x2E and +0x30.
- None of +0x28's ten values occurs in the executable, as a constant or otherwise (either byte order).
- vicerpf writes +0x0C as 0 and keeps +0x28 as it was (see Writing).

What they hold, from the 4,373 archives of 1.0.2.1:

- +0x28 is a function of the set of entry types (chunk 9): no type set has two values. One type: c0a92754
  for types 2-17 (and 73), da72573e for the others (11, 67, 70, 74, 87, 255, ...); two types: c0a92754,
  d98004d5 or 5a5b4c6f; three: abe9b070, 1c1945bb or d5c19f6b; four: 1481d21e or 333761b4; five:
  e7642d58. It is not a hash of the type list, of the column set (the same set appears under three
  values), or of any string of the executable (joaat, MurmurHash3). It reads as a class the build tool
  assigns.
- +0x0C is the length of the block after the last entry (next section): data.rpf 22,640 bytes for 699
  entries, appdata0.rpf 64 for 2, 0x1D2E0 for levels.rpf. It is not a function of the TOC (sizes, entry
  count, chunk or cipher counts: a linear fit over all archives misses by 10 KB at the median).

### Chunk 5 and the trailing block

Chunk 5 is `{ u32 key 0x10000003, u16 alg 0x10, iv[16] }`, the same in every archive. Every archive ends,
after its last entry, with a block of header +0x0C bytes. It is AES-CBC ciphertext: two archives with
two entries each share its first 16 bytes. Key 0x10000003 is not in the executable's key table
(present: 0x10000001, 2, 4, 0xE, 0x15 to 0x1A, 0x29 to 0x30), so the game cannot read the block and
neither can vicerpf. Rebuilt archives do not carry it, and their header +0x0C is 0.

## Sections (layout: 0x14087AFF0)

```
0x40          A  chunk directory: n x { u16 id, u16 0, u32 offset into B }, padded to 16
              B  chunk data, by id:
                 1  { u32 key, u16 alg, iv[16] }: key and IV of the rest of the TOC and the trailer
                 3  linked "\0\0\09VFPR" files { name[0x100], u64 id }
                 4  { u32 count, u32 2, u64[count] } sorted 64-bit hashes (1,398 archives)
                 5  { u32 key 0x10000003, u16 alg 0x10, iv[16] }, the same in every archive: the key of the trailing block (above)
                 6  signature (below)
                 7, 8, 11, 12  in some archives; not decoded
                 9  { u8 count, u8 types[count] }: the types of the archive's entries, sorted, 0xFF for
                    untyped (data.rpf: 03 00 0b 0e = rpf, zmt, zdatb); types past 0x12 are registered
                    at run time. 8 or 16 bytes.
align16       C  column descriptors: { u64 name hash, u32 distinct values, u32 data offset, u16 stride, u16, u32 }
align(width)  D  per entry, per main column: index of its value (all ones = none)
align8        E  column values (main columns)
TOC end       trailer: per entry, per trailer column: index; then align8: trailer column values
```

A value: `base + offset + stride * index` (0x1455B2600), base = E for the first
`columns - trailer columns` columns, the trailer data otherwise.

## Encryption of the TOC (0x1408EC200 -> 0x140A34890, 0x1406BD040)

- `[0x40, A end + B size - header +0x30)` : AES-256-CBC, key 0x10000001, fixed IV.
- `[that, TOC end)` : AES-256-CBC with the key and IV of chunk 1 (per archive). No chunk 1: plain.
- `[TOC end, header +0x04)` (the trailer) : a second AES-256-CBC stream with chunk 1's key and IV,
  starting over from the IV (0x1408EC360).

## Signature (chunk 6; 0x1408EC210 -> 0x1428CE530 -> 0x140DAED40 -> 0x140DAED80)

Chunk 6 = { u8 scheme (1), u8 0, u16 key id (1), sig[0x100], 12 zero bytes }. The key is entry
`id << 32 | 5 << 24` of the key table: a 294-byte DER RSA-2048 public key (e = 65537) at 0x1466FD4B0.
The signature is RSA PKCS#1 v1.5 with SHA-256 over a 32-byte message that is itself a SHA-256:

    signature = RSA-sign( SHA-256( SHA-256( TOC[0, 0x10) || TOC[0x18, sig) || TOC[sig + 0x100, TOC end)
                                            || TOC[TOC end, header +0x04) ) ) )

- The regions are built by 0x141FB2380 (scheme 1's builder; vtable 0x1462FE760: build, size 0x20,
  fill 0x1428CE8A0 = SHA-256 of the regions). Header [0x10, 0x18) (the archive id) and the 256
  signature bytes are left out; the 12 zero bytes after the signature are in.
- The verifier (vtable 0x1462FE540, set up at 0x140DAEF80) is given that 32-byte digest as its message
  and hashes it again, hence the double SHA-256.
- The bytes are hashed as the game holds them at that point (0x1408EC210: 0x140A34890 decrypts, then
  0x1428CE530 checks, then 0x1406BD040 and 0x1408EC360 decrypt the rest): the first stream
  [0x40, A+B end) decrypted; chunk 1's stream [A+B end, TOC end) and the trailer still as on disk.

All 4,373 archives of 1.0.2.1 (nested ones included) verify this way, and `vicerpf verify` checks it. A
rebuilt archive cannot carry a valid signature without Rockstar's private key.
The check only runs when bit 0 of the mounting device's flags is clear (0x1408EC200: `mov al,[rdx+8];
test al,1; sete dl`), and a failed check fails the open; vicerpf's mod loader turns `sete dl` into
`xor dl,dl` in memory so rebuilt archives load.

## Columns

| Hash | Stride | Meaning |
|---|---|---|
| 0x73BCB72DCE74F11F | 8 | name: low 64 bits of MurmurHash3 x64_128 (seed 0) of the lowercase name |
| 0xB7076B6245D35FB5 | 4 | joaat of the same name (resources, and entries looked up by 32-bit hash) |
| 0x33F70DFAF2C50989 | 24 | location: offset = (u64[0] & 2^40-1) << 4, stored = (u64[1] & 2^40-1) << 4, size = u64[2] & 2^44-1, type = byte +5, deflate flag = byte +6 (File data) |
| 0xBA180AFB232D1B4B | 20 | resource location: offset = u32[3] << 4, stored = u32[2] << 4, size = (u32[1] & ~0xF) + (u32[0] & 0x7FFFFFF0), type = byte +0x10, deflate flag = byte +0x11 (0 on every resource). u32[0] & 0x7FFFFFF0 is the virtual block's size and u32[1] & ~0xF the physical block's, exact (not page-rounded); the low bits are flags: u32[0] bit 31 and its low 4 bits, u32[1] low 4 bits. Each takes exactly one value per resource type (36 types, 1,153,560 resources); u32[1] & 0xF takes eight values over the types, not always 3 |
| 0x4EAA16DD829995BC | 16 | location: offset = u32[1] << 4, stored = u32[0] << 4, size = u64[1] & 2^48-1, type = byte +0xE, deflate flag = byte +0xF |
| 0x286030A358A789FB | 64 | file cipher, optional per entry (the reader asks has-column at 0x1428CD428): { u32 key, u16 alg 0x11, iv[16], u16, u64 head, u64 enc, u64 skip, u64 tail, u32 flags } |
| 0xE0C12D7A5D4884C5 | 8 | chunks: { u32 offset of the chunk table from this value, u16 count, u8 8 (in every 1.0.2.1 archive; new chunk values are written so), u8 format } |
| 0x97C27D974803FFEC, 0xD07A10F04686160D, 0x14DCDA113546FB3E, 0x14BB5EE5D9F29CA6, 0x24555172AC4A2929, 0xF87F70B45142A585 | 8 | arrays (below): { u32 offset of an array from this value, u32 count }. 0x97C27D's arrays are indices into chunk 4; 0xD07A10's are floats; the other four are not decoded |
| 0xEA2E64902A50E4B8 | 12 | (trailer, 338 archives) { u32, u32 offset of an array from this value, u32 count }, the array of u32. The game reads it at 0x1423D1975 (from 0x143E5BEE4) |
| 0x5A9C2ED48D5E0959, 0x2B551F38BCA38F34 | 8 | (trailer, 316 and 193 archives) not decoded; every row points into the area after the trailer rows |
| 0x354D34A2F99040D1, 0xEACDFB5A68C99445 | 28, 4 | (trailer, 970 and 315 archives) not decoded; nothing in them points into the TOC: no u32 field of their 92,120 and 2,749 rows resolves into the area after the rows |
| 0x658E1EF6E7B629CA, 0x938FA71DA04CF30D | 80, 96 | (trailer, 316 and 59 archives) not decoded |
| 0x90456C0FBC4D5746 | 8 | inline u64 group tag: 3 distinct values over 1,258 entries of data.rpf (d44c036ddf80dd6d on 1,244). The game reads it at 0x141DEF294 and files (archive, entry) under the value in a table at 0x149E58218 (0x14155FFF0) |
| 0xB6F5BDB2C66DA2E9 | 8 | (trailer) u64 per entry, on all 1,255,039 entries, not identified. Not of the decoded contents alone: in common.rpf eight entries decode to the same 1398 bytes and have eight different values (each is encrypted with its own IV, so the stored bytes differ). Not xxh64, XXH3-64/128, MurmurHash3, FNV-1a, CRC32/Adler or a truncated MD5/SHA-1/2/3/BLAKE2 of the stored or decoded bytes, unseeded or seeded with the name hash. The game never looks the column up (its hash is not in the executable); the signature covers it |

Location readers: 0x1400C6950 (offset), 0x141330AD0 (stored), 0x141331670 (size), 0x14056ED70 (type).

### Array columns

The six array columns hold `{ u32 offset of an array from the value's own address, u32 count }` (the
chunk column has the same shape). For 0x97C27D the game reads it at 0x1404657B0: `value address +
[value]`, `count = [value+4] & 0x1FFFFFFF`; an element is `[value+4] >> 29` bytes (2 in 118,639 values,
1 in 16,285). The other five have 0 in those bits; their elements measure 8 bytes (0x14BB5E) or 4. The
columns are in 1,519 of the 4,373 archives (378,069 entries; all nested: levels.rpf 1,325, anim.rpf 81,
story000.rpf 63, packs.rpf 33, shared_minigame000.rpf 9, data.rpf 3, others 5). Four of the six are
trailer columns in 175 archives (0x14BB5E 91, 0x14DCDA 70, 0x24555172 13, 0xF87F70 1).

Where the arrays lie, in all 4,373 TOCs: the rows of a section (main, trailer) are followed by 0 or 8
zero bytes, then by one run per column that has out-of-line data, in column order; a run holds every
array of its column and ends where the next starts (the chunk tables are the chunk column's run). No
row has a count of 0 and no two rows share an array (363,676 rows). So a copy of an archive's arrays
can move each run as bytes, without knowing an element's size (Writing).

Other columns point out of line too: 0xEA2E64902A50E4B8, and every row of 0x5A9C2ED48D5E0959 and
0x2B551F38BCA38F34, into the area after the trailer rows. 407 nested archives have such a column and
none of the six: 316 with 0x5A9C2E (levels.rpf 297, story000.rpf 10, shared_minigame000.rpf 9) and 91
of levels.rpf with only 0xEA2E64, whose one array there is a zero u32. vicerpf reads them and does not
rewrite them (Writing).

## Names and types

An entry is found by its type and either its 64-bit name hash or its joaat (0x14056F130, 0x14056EC70).
Names are paths relative to the archive's mount point (`data/ui/loose/map/data/gps`), or bare names in
most nested archives (`picador`), lowercase. A typed entry's name has no extension: the type supplies it
from the table of `char*` at 0x1462FCD30 (row 0, Xbox Series: `rpf zmf zdr zft zdd ztd zbn zbd zpd zbs
zsd zmt zsc zcs zdatb zbdr zbdd zbft zvert` for types 0 to 0x12; 0x144EBBC60). Type 0xFF = none: the name
keeps its own extension (`setup2.xml`). Nested archives are type 0. The archives hold no names; the game
keeps hash -> string tables only at run time (0x14553D070, 0x144DA8040).

## File data (0x1428CD3B0, 0x1413307E0)

1. Read `stored` bytes at `offset` (relative to the archive's start; nested archives are entries
   stored raw, opened in place).
2. Lead bytes. A resource has 16 zero bytes ahead of its chunks: 1,153,560 of 1,153,560 resources. The
   game adds 16 to a resource's position (`mov edi,0x10` at 0x1425934B8, in the loader 0x142593450), so
   a resource stored without them is read 16 bytes late. None of the 24,492 files with a chunk table has
   any. The 16 are exact. The stored bytes are the lead, then the chunks, each padded to 16.
3. File cipher (alg 0x11): AES-256-CTR, 128-bit big-endian counter from the IV, over the chunk data
   (length L): the first `head` bytes, then `enc` of every `enc + skip` up to `max(L - tail, head)`,
   then all of the last `tail` bytes (0x1428CEBC0, 0x141616150); the counter follows the byte position.
   Descriptor: head, enc, skip, tail = u64s at +0x18, +0x20, +0x28, +0x30.
4. Chunks (0x14550DB40), per format:
   - 2: pad = (d >> 58) & 0xF, total = (d >> 28) & 0xFFFFFF0, size = (d & 0xFFFFFF) << 4, codec = d >> 62
   - 3: stored = 0x10000 - (d >> 16 & 0xFFFF), pad = d >> 16 & 0xF, size = 0x10000 - (d & 0xFFFF), codec = d >> 60 & 3,
     offset = (d >> 32 & 0xFFFFFFF) << 4
   - 4: pad = (d >> 52) & 0xF, total = (d >> 24) & 0xFFFFFF0, size = d & 0xFFFFFFF, codec = d >> 56 & 3

   A chunk's position is the sum of stored + pad of the chunks before it, from the end of the lead bytes,
   for formats 2, 3 and 4. The game does not read the format-3 offset field; it holds the same sum in
   units of 16 (the game's files have it, and the writer writes it). Written back, the words are
   `codec<<62 | pad<<58 | (stored+pad)/16<<32 | size/16` (2), `codec<<60 | offset/16<<32 |
   ((0x10000-stored)&0xFFFF)<<16 | ((0x10000-size)&0xFFFF)` (3) and `codec<<56 | pad<<52 |
   (stored+pad)/16<<28 | size` (4). All three re-encode every chunk of the 22 archives exactly.

   Codec 3 = zlib (streams start `78 DA`), 0 = stored. Only codec 3 is inflated; any other codec
   is a DirectStorage request without decompression whose destination size is the stored size. In the game's files codec
   3 holds exactly when stored < size and codec 0 when stored = size. Stored chunks are not rare:
   22,081 resources have one (levels.rpf 20,433, packs.rpf 1,157, story000.rpf 376,
   shared_minigame000.rpf 93, story000_script.rpf 11, anim.rpf 7, 4 in other archives; by type zbn 1,668, zmt 172, zdr 33,
   zdd 2, untyped 20,206). In 20 zdr and zdd it is in the physical block. No .ztd has one.
5. An entry without a chunk table is one raw deflate stream when the byte after the type byte of its
   location is 1: byte +6 of the 24-byte location, +0x11 of the resource location, +0xF of the 16-byte
   location (0x1400F62E0, vtable slot 0x2F8). It is 1 on exactly the 161 deflate entries (156 .zmt in
   data.rpf's credits archive, 4 in story000.rpf, 1 in levels.rpf) and 0 on every other entry. The test
   "size > stored" gives the same answer on all 1,255,039 entries.

### Storage forms

Every one of the 1,255,039 entries (22 archives, 4,373 with the nested ones) has one of these:

| Form | Entries | Format | Stored bytes |
|---|---|---|---|
| resource | 1,153,560 | 2: 1,139,128; 4: 14,432 | 16 lead bytes, chunks |
| file with a chunk table | 24,492 | 3: 24,436; 4: 56 | chunks of 64 KiB (the last smaller), no lead |
| file without a table | 76,826 | none | the bytes as they are (sounds `.awc` 69,285, nested archives 4,351, movies `.bk2` 797, others) |
| raw deflate | 161 | none | one deflate stream, flag byte 1 |

The 14,432 format-4 resources and the 56 format-4 files are in eight levels.rpf archives
(downtown_south, `ds_*`), where every table is format 4. The 56 files are one chunk each, at most 20,984
bytes. A table's cap on a piece is 32 MiB under format 2 and 8 MiB under format 4.

### Memory map of a resource

Loader 0x142593450 -> 0x1402B7EC0 -> 0x142A8C560 -> 0x1428C97C0 -> 0x1428C9960; map builder 0x144EFC910
and 0x144EFCAA0. The game builds the map from the two size words of the location alone: at most four
map blocks, of `virtual & 0x7FFF0000`, `virtual & 0xFFF0`, `physical & 0xFFFF0000` and `physical & 0xFFF0`
bytes (zero ones left out), with source bases 0x50000000 and 0x60000000 running on. It takes the chunk
table as it is and pours the chunks into those map blocks in table order; the next map block starts when the
cursor reaches the map block's size. So the chunk sizes must fill each map block exactly, and no chunk may
straddle the end of the 64 KiB-multiple part. A chunk does not get memory of its own: pieces of 32 MiB
(8 MiB under format 4) share one map block.

The game's own tables do this: each block is cut into pieces of the cap, then the whole 64 KiB part of
what is left, then the remainder (for example 262,144 + 4,096). The virtual block comes first, then the
physical. In all 1,153,560 resources nothing lies across two blocks, and a texture's pixels start exactly
at a chunk boundary.

The two crashes of 2026-12-02 were in the texture dictionary's place function 0x1423C5540 (handler
vtable 0x1461CF7C0, object vtable 0x146623780; root: +0x08 page map, +0x20 hash array, +0x30 pointer
array, count u16 +0x38). The value 1 that the pointer fix-up 0x144DA62D0 stopped on is the dictionary's
own +0x18 field, read 16 bytes too far in: the lead bytes were missing.

### Placement of entries

In all 1,255,039 entries an entry is 4 KiB aligned or lies wholly inside one 4 KiB page, and every entry
with stored > 4096 is 4 KiB aligned.

## The cipher

AES-256 (14 rounds) in table form: `0x145642C50` decrypts, `0x1456437C0` encrypts. Static input-byte
tables (16 x 256) and T-tables (16 x 1 KB) are at 0x146036F30 / 0x146037F30 (decrypt) and
0x146040F30 / 0x146041F30 (encrypt). Each key is a 4340-byte blob: u32 magic (0x4E3B9B8E decrypt,
0x2718CE5D encrypt), 60 round-key words, 16 x 256 last-round output tables. Key table: 24 entries
of { u64 id << 32 | flags << 24, u64 blob, u64 length } at 0x1466E5900 (filled by 0x1456C9600).

## Writing (vicerpf's choices, not the game's format)

- The TOC is written in the clear: header +0x2E = 0, and chunk 1 dropped, since the game decrypts the
  rest of a TOC whenever chunk 1 is there (0x1408EC210 -> 0x1406BD050). Chunk 9 is rewritten to list the types of
  the entries written. Each chunk is padded to 8 and the section B to 16. Header +0x30 is kept as it was
  even when it no longer matches; only decryption (0x140A34890) reads it, and a clear TOC is not
  decrypted. Chunk 4 is copied as it is and an added entry's name is not put in it; what the game uses
  it for beyond 0x97C27D's indices is not known.
- Header +0x0C is written as 0: the block it sizes is not written (Chunk 5 and the trailing block).
  +0x28 is kept as it was.
- Columns keep the archive's own set and order (sorted by hash, trailer columns last, flagged 1 in the
  descriptor's u16). A replaced entry keeps every column it had except three: the cipher (the new
  contents are not encrypted), the chunk table (rebuilt) and the digest (an unknown function of the old
  contents; the game never reads it). Column 0x90456C0FBC4D5746 is kept.
- Values are dictionaries: equal values share a row, except locations and chunk values (each points at
  its own chunk table, written after the main column values). Index width: the smallest of 1, 2 or 4
  bytes whose all-ones value is above the number of rows.
- The six array columns are carried: each column's run (Array columns) is copied as it is to its new
  place, at an address with the same alignment modulo 16, and one delta per column is added to every
  row's offset. No element size is needed. A value is held as the place of its array, so equal values
  still share a row. An ignored test does this to every TOC of the package: the 499,128 arrays of the
  1,519 archives come out the same with no change, and with one entry replaced by its own contents.
- An archive is refused when it has a column outside the known ones (the first eight of the table, the
  six array columns, 0x90456C0FBC4D5746, 0x354D34A2F99040D1 and 0xEACDFB5A68C99445), since what such a
  column points at cannot be moved, or when it holds table data after its rows that no known column
  points at. That is 407 nested archives (Array columns); the message says which column.
- A change replaces the entry of its name and type. Two entries of an archive may share a name hash:
  6,705 entries in 310 archives share one with an earlier entry, none also its type (a `.ztd` and an
  untyped file of one name, for example). A change without a type (a name without one of the
  executable's extensions) also replaces the entry of that name whose type has no extension (466,359
  entries have a type of 64 to 115), which keeps its type; when two such entries share the name, the
  change is refused, since which one is meant is not known.
- New contents take the form of the entry they replace (Storage forms):
  - resource: 16 zero bytes, then the chunks of the virtual block and of the physical block, each cut
    as in Memory map of a resource, in the entry's own format; each chunk is zlib when that is smaller,
    else stored. The new virtual size goes into the location's u32[0]; its flag bits are kept (a
    replacement keeps the type). A resource with a physical block must keep its length: the file does
    not say where the virtual block ends, so another length cannot be split, and the change is
    refused. The new virtual block must be a nonzero multiple of 16 bytes (the low 4 bits of the size
    field are flags); other lengths are refused. Texture edits keep a resource's length; PSIN and text
    edits keep or only grow the virtual block. So nothing vicerpf produces itself is refused.
  - file with a chunk table: chunks of 64 KiB, the format-3 offset field set. Under format 4 only one
    chunk of at most 64 KiB is written; a larger file is refused.
  - file without a table: the bytes as they are.
  - raw deflate: one deflate stream, flag byte 1 kept, which must come out smaller than the contents.
- An added entry never takes the deflate form: it gets the archive's chunk form. A type whose entries
  are files and resources takes the first file form; the add is refused only when every entry of that
  type in the archive is a resource, and the message names the archive and why. An added nested archive
  (type 0), or an added entry in an archive without a chunk column, is stored as it is.
- Layout: each entry keeps its own old alignment (up to 64 KiB); a new one is aligned to 4 KiB. After
  that, an entry that does not fit in what is left of its 4 KiB page is aligned to 4096 (Placement of
  entries).
- `write::check` runs everything `rebuild` does up to writing data (forms, new entries, layout, TOC),
  so the refusals show without copying the archive. An error from a change names the entry's name hash
  and the archive.

In the game so far: on 2026-12-01 a rebuilt archive with one changed ordinary file (data\version.txt)
loaded. On 2026-12-02 two launches crashed on resources written by the old writer (Memory map of a
resource); a later launch that day ran for about 13 minutes on a rebuilt data.rpf,
audio.rpf (28.5 GB) and textures.rpf, made by two installed mods and one `mod live` pack, with ViceHook
loaded as well, and was closed normally. VIctory's request log (`--set VICTORY_DSTORAGE_LOG=<file>`)
shows 813,549 DirectStorage requests, none failed. The archives were written by the writer as it is now
but for one thing: a label that two mods changed still had the losing text in the table, with nothing
pointing at it (a later edit of a label now replaces an earlier one). What that run showed, and what it
did not:

- Text table (JSON): the game read the rebuilt `global` of american_final.rpf (one zlib chunk, 1,435,717
  stored bytes for 3,932,160), and a scan of the emulator process's memory found the mods' edited texts
  in the decompressed string page. No edited label was seen on screen.
- PSIN (XML): the game read the rebuilt `main_colortable.zmt` whole, and the scan found its edited
  bytes in memory.
- Textures (PNG): the game read three rebuilt texture dictionaries stored in uncompressed chunks by
  `mod live`, their pixels unchanged until the live edit.
- Live edit: the PNGs of two pause menu dictionaries were painted while the game ran, and `mod live`
  wrote both into the open archive. When the menu was opened again the game read pausemenu_textures.ztd
  again (its three chunk requests, 74 seconds after the first read and 27 seconds after the edit) and
  drew the painted icons of the menu's first page, without a restart. The other one,
  pausemenu_map.ztd, was read once, after the edit, and the map screen still showed its filter icons
  unpainted. Why is not known: the game may draw them from a texture store (data\ttdb\ui).
- Two mods: both were installed together, the install named the text table both change and said that
  the later mod wins where they change the same label, and the scan found the texts of both. Which text
  the shared label has in the game was not read back there (the rebuilt table decodes to the later
  mod's). Uninstalling them left the mods folder as it was.
- Not shown: the replaced sound and the replaced loading spinner texture, which the game did not ask
  for in that session (it read 383 other sounds of the rebuilt audio.rpf without error); and a texture
  stored in zlib chunks by `mod pack`, since the textures drawn were `mod live`'s.

## Looking at a TOC

`vicerpf toc archive.rpf > toc.bin` writes the header, TOC and trailer decrypted; `docs/rpf9.hexpat`
is an ImHex pattern for such a dump (header, chunk directory, the known chunks, column descriptors,
indices, and the name, joaat, location, chunk and cipher values). Checked with ImHex 1.38.1's
pattern-language runner on common.rpf's dump (`imhex --pl format -i toc.bin -p docs/rpf9.hexpat -o
out.json -I <ImHex>/includes`): its 418 names and joaats are the ones `vicerpf ls` reads, and its
first location is `data/glass/0x0_crack_0.txt` (offset 0x81430, stored 48, size 92). Chunks an archive
lacks (chunk 1 in a rebuilt one) come out as empty arrays.

## Entry formats `convert` reads

These are the formats inside the entries, not RPF9 itself; each module's doc comment has the details.

- **Texture dictionaries** (`.ztd`, src/texture.rs): pgDictionary in the virtual block, grcTexture
  headers (width +0x38, height +0x3A, depth +0x3C, DXGI +0x3F, tile mode +0x40, levels +0x42 & 0x1F,
  elements +0x08, pixels +0x18 in the physical block, which follows the virtual block: the resource
  location's u32[0] & 0x7FFFFFF0 bytes). Every Xbox texture seen uses tile mode 5, Gfx10 4 KiB tiles
  with the mip tail of bcpack-rs; element bit patterns (lowest address bit first): 16-byte blocks
  `yyxxyxyx`, 8-byte blocks `xyyxxyxyx`, 4-byte pixels `xxyyyxyxyx`, 2-byte pixels `xxxyyyxyxyx`.
  The dictionary's root: +0x08 page map, +0x20 hash array,
  +0x30 pointer array, count u16 +0x38; the game places it in 0x1423C5540 (Memory map of a resource).
- **Text tables** (`data/lang`, src/texttable.rs): a resource with `0DRP` at +0x10 and regions
  { u32 kind, u32 size, u64 pointer } listed at +0x38, their count the u16 at +0x4C (the u32 at +0x48
  counts kinds: 4). Kinds: 0x10 a page of strings (UTF-8, 0-terminated; one page per MiB of text, in
  order: american_final.rpf's `global` has three), 0xA8478889 the values (16 bytes; the second u64 =
  string offset << 20 | (4 + page)), 0x0101 a hash map (control bytes, then slots { u32 label hash,
  u32 0, u64 value index << 24 | 1 }; one slot per value), 0x99331089 16 bytes whose second u32 is the
  number of values. The labels are 32-bit hashes; their text is not stored. A text table is a PSO
  resource; its root object at offset 0 has +0x08 a pointer to the page map block (0x10 bytes + 8 per
  memory block; the base constructor 0x144DA6330 fills one 8-byte entry per block at load, so a rebuilt
  table must not have more blocks than the original), +0x10 `0DRP`, 0x7A, +0x20 the root structure's id
  (2), +0x28 structure schemas (count u16 +0x48), +0x30 enum schemas (count u16 +0x4A), +0x38 the
  structure arrays vicerpf calls regions (count u16 +0x4C), +0x40 a pointer to 8 zero bytes after the
  schemas, +0x4E u16 = the used size in 4 KiB pages, 0 when all pages are in use. A string is
  referenced as `offset << 20 | (region index + 1)`, resolved through the region list, which is the only
  place a string page's address is held; the game's own tables put regions past the +0x40 target
  (japanese and russian `global`: a region in the remainder block). After placing a resource the loader
  (0x142593560, after the call at 0x142593E8E) asks the type's handler for a used size (vtable slot
  +0x20) and frees what lies past it. For PSO resources (handler vtables 0x1461CED80, 0x1461CF6B0,
  0x14633C5E0; functions 0x14089AE90, 0x142221680) that size is `u16[root + 0x4E] << 12`, and 0 skips
  the trim. One virtual block larger than 64 KiB is never trimmed; one of 64 KiB or less is cut to the
  used size; with two virtual blocks a used size inside the first drops the second. In 52 of 52 tables
  sampled +0x4E is `ceil(end of the region data / 4096)` when that is less than the block's page count,
  else 0 (46 of the 52 have 0). Writing back (vicerpf): changed texts are appended to the last page,
  which moves to the end of the resource; its region record gets the new size and pointer, and the
  values their new offsets; the resource is zero-padded to a multiple of 64 KiB (its virtual block is
  then one chunk) and must stay under 32 MiB; +0x4E is written as 0, so nothing is trimmed (a nonzero
  +0x4E on a small padded table would free the moved page).
- **AWC** (src/awc.rs): codec 0x0B is Opus, as u16 length + packet in 2 KiB pages (20 ms CELT
  fullband frames seen), with 312 samples of encoder delay and up to a packet of padding past the
  header's sample count. Header changes from GTA V: with flag 0x10000 a u16 per stream gives its
  first tag, followed by (2n + 1) u32 and the tags; flag 0x400000 adds a u32 before them. A sound's
  tags: 0x55 data, 0x76 format (32 bytes: u32 samples, u32 loop (-1), u16 rate 48000, s16 headroom,
  u32 samples again, ..., u16 +0x1A the first peak, u8 +0x1C codec, u8 +0x1D 1), 0xA3 seek table
  (u32 per page: the page's first sample, then the last packet's first sample), 0x36 peaks (u16 per
  4096 samples after the first: floor(samples / 4096) - 1 of them), 0xBD markers (rare). Music
  streams have 0x48 (blocks) instead of 0x76: { u32 blocks, u32 block size, u32 channels }, then per
  channel 16 bytes { hash, u32 length in units, s16 headroom, u16 48000, u8 codec, u8 Opus channels,
  u16 }; a unit is a sample times the Opus stream's channels. Each block (smaller than the block size,
  the last cut to its pages): per channel 24 bytes { -1, pages, skip (units), units, 0, 0 }, a u32 per
  page (its first unit, from the stream's start), padding to 2 KiB, then each channel's pages (packets
  stop 2 bytes short of a page's end). Tag 0xA3 holds each block's first unit. The game pages each
  channel continuously and repeats a page that crosses a block's start (its skip says how far in the
  block starts); a channel's last block does not count its last packet. Writing back (vicerpf): new pages, seek table and peaks
  go at the end of the file and their tags point there; the format's two sample counts are updated.
- **PSIN** (src/psin.rs): sections PSIN, LSCH (struct schema: 32-byte headers { name, signature, ...,
  0xAA x 8, size, ..., u16 members }, then 16-byte members { name, offset, u8 type, u8 sub, u16 ref,
  u32 extra }), LENM, LSNS, LGID, LRSC (holds its own `0DRP` resource) and CHKS. Members named 0x100
  describe the element type of the container member that follows them. Type codes seen: 21 and 33
  (4 bytes), 32 (2 bytes), 80 (a fixed array of the element before it), 5, 7, 74, 92, 117 (16 bytes:
  a container). The PSIN section: a table of blocks { u32 type hash, u32 size, 0xAA x 8 }, then the
  blocks aligned to 16, the first holding the root struct. References are u64: block number (from 1)
  in the low 12 bits, offset in it from bit 20. Arrays: type 82 { u64 ref, u16 count, u16 capacity },
  type 92 { u32 count, u32 capacity, u64 ref }; the full type table is in src/pso.rs. CHKS: { u32 BE
  file length, u32 BE checksum, 0x7A707070 }, the checksum joaat over signed bytes (movsx), seeded
  0x3FAC7125, of the whole file with those two fields zeroed (0x144DD1900, from the reader at
  0x14407E6B0, which checks it when its caller asks).
- **Models** (`.zdr`, `.zdd`, `.zft`; src/model.rs): resources as for textures (virtual-block
  pointers 0x50000000 + offset, physical 0x60000000 + offset).
  - Drawable: +0x10 shader group, +0x30/+0x40 bounds, +0x50 the high-detail model list { pointer to
    model pointers, u16 count }. A dictionary or fragment holds drawables inside other structures.
  - Shader group: +0x10 shader pointers, +0x18 u16 count. Shader: +0x00 name hash, +0x08 parameter
    values, +0x10 texture pointers, +0x20 parameter table { u8, u8 texture count, ... } then 8-byte
    { joaat of the name, u32 }: for a texture, the second word / 4 is its place among the texture
    pointers (0xC8E8C282 `DiffuseTex`, 0x1E77BF4C `BumpTex`, 0xC6F46E79 `SpecularTex`). A texture
    object's +0x30 points to its name record, whose +8 is the 64-bit hash the texture stores
    (`.ttpf`, ETPF index) are keyed by; 0x5D7A3A87CC19967D stands for no texture.
  - Model: +0x08 geometry pointers, +0x10 u16 count, +0x18 bounds, +0x20 u16 shader index per geometry.
  - Geometry: +0x08 vertex buffer { +0x08 u32 length in units, +0x0C u16 unit (4), +0x18 data
    (physical), +0x40 declaration }, +0x40 meshlet object { pointer to a buffer of the same shape,
    u16 meshlets, u16 triangles, ... }.
  - Declaration: 52 slots: u32 offsets (into the vertex data), then u8 sizes at +0xD0 and u8 formats
    (DXGI numbers) at +0x104. The vertex data is one stream per slot (structure of arrays) after a
    header. Slots seen: 0 position, 4 normal (4 bytes, packing not known), 9 or 11 tangent, 16-17
    and 20-21 skinning, 24-26 colours (R8G8B8A8), 28-31 texture coordinates (format 0x26: two
    signed 16-bit integers, 8192 a texture), 33.
  - Position, format 0x10 with 8 bytes: one 64-bit word, fields A = bits 8-31, B = bits 32-47 above
    bits 0-7, C = bits 48-63; a value is field * scale + offset, with three float offsets at header
    +0x60 and scales at +0x70. Header +0x6C says which axis the 16-bit field C is: 0: (A, B, C) =
    (z, y, x); 1: (z, x, y); 2: (x, y, z). Format 6 with 12 bytes: three floats, header 0x60 bytes.
    Blender's bounds of a converted vehicle equal the drawable's own.
  - Meshlets (physical): { u16 count, u16, u32 triangles, u32 vertex references }, then 16 bytes a
    meshlet { u16, u16, u16 first reference, u16 first triangle, u32, u16, u16 }, then the triangles
    (u32: three 7-bit indices into the meshlet's references, the meshlet's number above them), then
    the references (u16 vertex numbers; a meshlet has up to 128).
  - `.zvert`: a dictionary (+0x10 pointers, +0x18 u16 count) of vertex buffers of that shape, with
    no meshlets.
