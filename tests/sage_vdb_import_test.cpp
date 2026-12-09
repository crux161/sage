// SPDX-License-Identifier: Apache-2.0
#define SAGE_VDB_IMPORT_TEST
#include "../tools/sage_vdb_import.cpp"
#define REQUIRE(x)                                                                                 \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "Failed line %d: %s\n", __LINE__, #x);                            \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
struct Bytes {
    uint8_t *data;
    size_t size;
};
static SageResult read_bytes(void *raw, uint64_t offset, void *dst, size_t n) {
    auto &b = *static_cast<Bytes *>(raw);
    if (offset > b.size || n > b.size - offset)
        return SAGE_ERR_ARGUMENT;
    std::memcpy(dst, b.data + offset, n);
    return SAGE_OK;
}
int main(int argc, char **argv) {
    REQUIRE(argc == 2);
    openvdb::initialize();
    auto density = openvdb::FloatGrid::create(0);
    density->setName("density");
    density->transform().preScale(.5);
    density->transform().postTranslate(openvdb::Vec3d(1, 2, 3));
    density->getAccessor().setValue(openvdb::Coord(0, 0, 0), 1);
    density->getAccessor().setValue(openvdb::Coord(1, 0, 0), 3);
    auto temperature = openvdb::FloatGrid::create(0);
    temperature->setName("temperature");
    temperature->transform().postTranslate(openvdb::Vec3d(1, 2, 3));
    temperature->getAccessor().setValue(openvdb::Coord(0, 0, 0), 1300);
    temperature->getAccessor().setValue(openvdb::Coord(1, 0, 0), 1400);
    openvdb::io::File(argv[1]).write({density, temperature});
    VdbInput input;
    input.frames = {argv[1], argv[1]};
    auto &d = input.desc;
    d.dimensions[0] = 2;
    d.dimensions[1] = d.dimensions[2] = 1;
    d.origin[0] = .75f;
    d.origin[1] = 1.75f;
    d.origin[2] = 2.75f;
    d.voxel_size_m = .5f;
    d.frames_per_second = 24;
    d.frame_count = 2;
    d.mip_levels = 2;
    d.density_max = 8;
    d.temperature_max_k = 6500;
    d.encoding = SAGE_VOLUME_ENCODING_FP16;
    d.context = &input;
    d.read_frame = read_vdb_frame;
    Bytes bytes{};
    REQUIRE(sage_volume_compile(&d, nullptr, &bytes.data, &bytes.size) == SAGE_OK);
    SageVolumeSource source{&bytes, bytes.size, read_bytes};
    auto *player = sage_volume_open(nullptr, &source, nullptr);
    REQUIRE(player && sage_volume_seek(player, 1.0 / 48, 0) == SAGE_OK);
    for (int i = 0; i < 2; ++i) {
        float pos[] = {1 + .5f * i, 2, 3};
        SageVolumeSample sample;
        REQUIRE(sage_volume_sample(player, pos, 0, &sample) == SAGE_OK);
        REQUIRE(sample.density == 1 + 2 * i && sample.temperature_k == 1300 + 50 * i);
    }
    sage_volume_close(player);
    sage_free(nullptr, bytes.data);
    input.temperature = "-";
    REQUIRE(sage_volume_compile(&d, nullptr, &bytes.data, &bytes.size) == SAGE_OK);
    sage_free(nullptr, bytes.data);
    input.density = "missing";
    REQUIRE(sage_volume_compile(&d, nullptr, &bytes.data, &bytes.size) == SAGE_ERR_ARGUMENT);
    REQUIRE(!bytes.data && !bytes.size);
    std::remove(argv[1]);
    std::puts("sage_vdb_import_test PASSED");
    return 0;
}
