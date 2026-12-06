// ImHex pattern for an RPF9 header and table of contents, decrypted: `vicerpf toc archive.rpf > toc.bin`.
// The layout is the one docs/FORMAT.md describes (0x14087AFF0 in the 1.0.2.1 executable).

#pragma description GTA VI RPF9 table of contents (decrypted)
#pragma endian little

import std.mem;

fn align(u128 x, u128 a) { return (x + a - 1) / a * a; };

enum Column : u64 {
    Cipher          = 0x286030A358A789FB,
    Location        = 0x33F70DFAF2C50989,
    ResourceLoc     = 0xBA180AFB232D1B4B,
    AltLocation     = 0x4EAA16DD829995BC,
    Name            = 0x73BCB72DCE74F11F, // low 64 bits of MurmurHash3 x64_128 of the lowercase name
    Joaat           = 0xB7076B6245D35FB5, // joaat of the same name
    Chunks          = 0xE0C12D7A5D4884C5,
    Digest          = 0xB6F5BDB2C66DA2E9  // trailer column
};

struct Header {
    char     magic[4];        // "9FPR"
    u32      toc_size;        // header + TOC + trailer
    u32      toc_end;         // start of the trailer
    u32      build_size;      // length of the block after the last entry (a multiple of 16), not read by the game
    u64      archive_id;
    u16      constant_7a00;
    u16      chunk_dir_count;
    u32      chunk_data_size;
    u16      columns;
    u16      trailer_columns;
    u32      entries;
    u32      build_class;     // build metadata (one of ten values, by entry types), not used by the game
    u8       index_width;     // 1, 2 or 4
    u8       flags;           // bit 0: sections 16-aligned
    u8       toc_cipher;      // 0: in the clear (dumps are decrypted whatever this says)
    u8       pad_2f;
    u32      after_signature; // bytes of section B after chunk 6 (encrypted with chunk 1's key)
    padding[0x40 - 0x34];
};

struct ChunkDir {
    u16 id;     // 1 key of the rest, 3 linked archives, 4 hash list, 5 key, 6 signature, 9 entry types
    u16 zero;
    u32 offset; // into section B
};

struct KeyChunk { u32 key; u16 alg; u8 iv[16]; };
struct SignatureChunk { u8 scheme; u8 zero; u16 rsa_key; u8 signature[256]; };
struct TypesChunk { u8 count; u8 types[count]; };

struct ColumnDesc {
    Column hash;
    u32    distinct_values;
    u32    data_offset;   // from the main values (or the trailer values for trailer columns)
    u16    stride;
    u16    is_trailer;
    u32    zero;
};

struct Location { u64 offset_type; u64 stored; u64 size; } [[format("fmt_location")]];
fn fmt_location(Location l) {
    return std::format("offset 0x{:X} stored 0x{:X} size 0x{:X} type {}", (l.offset_type & 0xFFFFFFFFFF) << 4,
        (l.stored & 0xFFFFFFFFFF) << 4, l.size & 0xFFFFFFFFFFF, (l.offset_type >> 40) & 0xFF);
};

struct ChunkValue { u32 rel_offset; u16 count; u8 eight; u8 format; };
struct FileCipher { u32 key; u16 alg; u8 iv[16]; u16 pad; u64 head; u64 enc; u64 skip; u64 tail; u32 flags; padding[4]; };

Header header @ 0x00;
ChunkDir chunk_dir[header.chunk_dir_count] @ 0x40;
u128 b_start = 0x40 + align(header.chunk_dir_count * 8, 16);

// the chunks whose layout is known
fn chunk_at(u16 id) {
    for (u32 i = 0, i < header.chunk_dir_count, i += 1) {
        if (chunk_dir[i].id == id) return b_start + chunk_dir[i].offset;
    }
    return 0;
};
// arrays of one, or none when the archive has no such chunk (chunk 1 is absent in rebuilt archives)
KeyChunk rest_key[chunk_at(1) != 0] @ chunk_at(1);
KeyChunk chunk5_key[chunk_at(5) != 0] @ chunk_at(5);
SignatureChunk signature[chunk_at(6) != 0] @ chunk_at(6);
TypesChunk entry_types[chunk_at(9) != 0] @ chunk_at(9);

u128 desc_start = align(b_start + header.chunk_data_size, 16);
ColumnDesc columns[header.columns] @ desc_start;
u128 index_start = align(desc_start + header.columns * 24, header.index_width);
u32 main_columns = header.columns - header.trailer_columns;
u128 values_start = align(index_start + main_columns * header.entries * header.index_width, 8);

// indices: entry e, column j -> row (all ones: no value)
struct Indices {
    if (header.index_width == 1) u8 index[main_columns * header.entries];
    else if (header.index_width == 2) u16 index[main_columns * header.entries];
    else u32 index[main_columns * header.entries];
};
Indices indices @ index_start;

// the values of the columns whose layout is known
fn values_of(Column c) {
    for (u32 j = 0, j < main_columns, j += 1) {
        if (columns[j].hash == c) return values_start + columns[j].data_offset;
    }
    return 0;
};
fn rows_of(Column c) {
    for (u32 j = 0, j < header.columns, j += 1) {
        if (columns[j].hash == c) return columns[j].distinct_values;
    }
    return 0;
};
u64 names[rows_of(Column::Name)] @ values_of(Column::Name);
u32 joaats[rows_of(Column::Joaat)] @ values_of(Column::Joaat);
Location locations[rows_of(Column::Location)] @ values_of(Column::Location);
ChunkValue chunk_values[rows_of(Column::Chunks)] @ values_of(Column::Chunks);
FileCipher ciphers[rows_of(Column::Cipher)] @ values_of(Column::Cipher);
