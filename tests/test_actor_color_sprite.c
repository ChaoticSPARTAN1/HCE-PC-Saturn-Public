#include "hc/actor_color_sprite.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

static void test_header_validation(void) {
    uint8_t h[12] = {'H','C','C','S', 0,3, 0,HC_MENU_COLORS, 0,HC_ACTOR_MAX_POSES, 0,HC_ACTOR_FLAG_CLUT4};
    uint16_t version = 0, poses = 0, flags = 0;

    assert(hc_actor_color_version(h, &version) == HC_OK && version == 3u);
    assert(hc_actor_color_v3_header(h, &poses, &flags) == HC_OK && poses == 8u && flags == HC_ACTOR_FLAG_CLUT4);

    h[5] = 2u;
    assert(hc_actor_color_version(h, &version) == HC_OK && version == 2u);
    assert(hc_actor_color_v3_header(h, &poses, &flags) == HC_INTEGRITY);

    h[5] = 5u;
    assert(hc_actor_color_version(h, &version) == HC_INTEGRITY);

    h[5] = 3u;
    h[9] = 0u;
    assert(hc_actor_color_v3_header(h, &poses, &flags) == HC_INTEGRITY);
    h[9] = HC_ACTOR_MAX_POSES + 1u;
    assert(hc_actor_color_v3_header(h, &poses, &flags) == HC_INTEGRITY);
    h[9] = HC_ACTOR_MAX_POSES;
    h[11] = 0u;
    assert(hc_actor_color_v3_header(h, &poses, &flags) == HC_INTEGRITY);
    h[11] = HC_ACTOR_FLAG_CLUT4;
    h[0] = 'X';
    assert(hc_actor_color_version(h, &version) == HC_INTEGRITY);
}

static void test_v2_bank_and_team_sprites(void) {
    enum { W = 8, H = 2, FBYTES = W * H * 2 };
    enum { TOTAL = 8 + 2 * (4 + HC_MENU_COLORS * FBYTES) + 2 * HC_ACTOR_TEAM_COLORS * FBYTES };
    uint8_t data[TOTAL] = {0};
    memcpy(data, "HCCS", 4);
    put_be16(data + 4, 2u);
    put_be16(data + 6, HC_MENU_COLORS);

    size_t at = 8;
    for (unsigned ed = 0; ed < 2u; ++ed) {
        put_be16(data + at, W);
        put_be16(data + at + 2, H);
        at += 4;
        for (unsigned c = 0; c < HC_MENU_COLORS; ++c) {
            data[at] = (uint8_t)(0x80u + ed * 32u + c);
            at += FBYTES;
        }
    }
    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned t = 0; t < HC_ACTOR_TEAM_COLORS; ++t) {
            data[at] = (uint8_t)(0xe0u + ed * 4u + t);
            at += FBYTES;
        }
    }
    assert(at == TOTAL);

    HcActorColorBank bank;
    assert(hc_actor_color_bank_open(data, TOTAL - 1, &bank) == HC_INTEGRITY);
    assert(hc_actor_color_bank_open(data, TOTAL, &bank) == HC_OK);
    assert(bank.version == 2u && bank.pose_count == 1u && bank.is_clut4 == 0u);

    HcActorPoseSprite ps;
    assert(hc_actor_pose_sprite(&bank, HC_XBOX, 5, false, 0, &ps) == HC_OK);
    assert(ps.is_clut4 == 0u && ps.clut.bytes == 0u && ps.pixels.bytes == FBYTES);
    assert(((const uint8_t *)ps.pixels.data)[0] == (uint8_t)(0x80u + 5u));

    assert(hc_actor_pose_sprite(&bank, HC_PC, 1, true, 0, &ps) == HC_OK);
    assert(((const uint8_t *)ps.pixels.data)[0] == (uint8_t)(0xe0u + 4u + 1u));
    assert(hc_actor_pose_sprite(&bank, HC_PC, 1, true, 1, &ps) == HC_INVALID_ARGUMENT);
}

static void test_v3_clut4_bank(void) {
    static const uint16_t dims[2][HC_ACTOR_MAX_POSES][2] = {
        {{16, 4}, {8, 6}, {8, 4}, {8, 6}, {8, 4}, {8, 3}, {16, 5}, {16, 5}},
        {{16, 4}, {8, 6}, {8, 4}, {8, 6}, {8, 4}, {8, 3}, {16, 5}, {16, 5}}
    };
    uint32_t stride[2] = {0, 0};
    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned p = 0; p < HC_ACTOR_MAX_POSES; ++p)
            stride[ed] += hc_actor_pose_frame_bytes(dims[ed][p][0], dims[ed][p][1], 1u);
    }
    const size_t header_bytes = 12u + 2u * 4u * HC_ACTOR_MAX_POSES;
    const size_t preview_bytes = header_bytes + (size_t)stride[0] * HC_MENU_COLORS;
    const size_t total_bytes = header_bytes +
        (size_t)(stride[0] + stride[1]) * (HC_MENU_COLORS + HC_ACTOR_TEAM_COLORS);

    uint8_t *buf = calloc(1, total_bytes);
    assert(buf != NULL);
    memcpy(buf, "HCCS", 4);
    put_be16(buf + 4, 3u);
    put_be16(buf + 6, HC_MENU_COLORS);
    put_be16(buf + 8, HC_ACTOR_MAX_POSES);
    put_be16(buf + 10, HC_ACTOR_FLAG_CLUT4);

    size_t at = 12u;
    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned p = 0; p < HC_ACTOR_MAX_POSES; ++p) {
            put_be16(buf + at, dims[ed][p][0]);
            put_be16(buf + at + 2, dims[ed][p][1]);
            at += 4u;
        }
    }
    assert(at == header_bytes);

    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned c = 0; c < HC_MENU_COLORS; ++c) {
            for (unsigned p = 0; p < HC_ACTOR_MAX_POSES; ++p) {
                uint32_t fbytes = hc_actor_pose_frame_bytes(dims[ed][p][0], dims[ed][p][1], 1u);
                buf[at + 2] = (uint8_t)(0x80u | ed);
                buf[at + 3] = (uint8_t)(c * 8u + p);
                buf[at + HC_ACTOR_CLUT4_BYTES] = (uint8_t)(0x10u | p);
                at += fbytes;
            }
        }
    }
    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned t = 0; t < HC_ACTOR_TEAM_COLORS; ++t) {
            for (unsigned p = 0; p < HC_ACTOR_MAX_POSES; ++p) {
                uint32_t fbytes = hc_actor_pose_frame_bytes(dims[ed][p][0], dims[ed][p][1], 1u);
                buf[at + 2] = (uint8_t)(0xc0u | ed);
                buf[at + 3] = (uint8_t)(t * 16u + p);
                buf[at + HC_ACTOR_CLUT4_BYTES] = (uint8_t)(0x20u | p);
                at += fbytes;
            }
        }
    }
    assert(at == total_bytes);

    HcActorColorBank bank;
    assert(hc_actor_color_bank_open(buf, total_bytes - 1, &bank) == HC_INTEGRITY);
    assert(hc_actor_color_bank_open(buf, total_bytes, &bank) == HC_OK);
    assert(bank.version == 3u && bank.pose_count == HC_ACTOR_MAX_POSES && bank.is_clut4 == 1u);
    assert(bank.width[0] == 16u && bank.height[0] == 4u);

    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned c = 0; c < HC_MENU_COLORS; ++c) {
            for (unsigned p = 0; p < HC_ACTOR_MAX_POSES; ++p) {
                HcActorPoseSprite ps;
                assert(hc_actor_pose_sprite(&bank, (HcEdition)ed, (uint8_t)c, false, (uint8_t)p, &ps) == HC_OK);
                assert(ps.is_clut4 == 1u);
                assert(ps.width == dims[ed][p][0] && ps.height == dims[ed][p][1]);
                assert(ps.clut.bytes == HC_ACTOR_CLUT4_BYTES);
                assert(ps.pixels.bytes == ((size_t)ps.width * ps.height) / 2u);
                assert(((const uint8_t *)ps.clut.data)[2] == (uint8_t)(0x80u | ed));
                assert(((const uint8_t *)ps.clut.data)[3] == (uint8_t)(c * 8u + p));
                assert(((const uint8_t *)ps.pixels.data)[0] == (uint8_t)(0x10u | p));
            }
        }
        for (unsigned t = 0; t < HC_ACTOR_TEAM_COLORS; ++t) {
            for (unsigned p = 0; p < HC_ACTOR_MAX_POSES; ++p) {
                HcActorPoseSprite ps;
                assert(hc_actor_pose_sprite(&bank, (HcEdition)ed, (uint8_t)t, true, (uint8_t)p, &ps) == HC_OK);
                assert(((const uint8_t *)ps.clut.data)[2] == (uint8_t)(0xc0u | ed));
                assert(((const uint8_t *)ps.clut.data)[3] == (uint8_t)(t * 16u + p));
                assert(((const uint8_t *)ps.pixels.data)[0] == (uint8_t)(0x20u | p));
            }
        }
    }

    HcActorColorSprite legacy;
    assert(hc_actor_color_sprite(&bank, HC_XBOX, 3, &legacy) == HC_OK);
    assert(legacy.width == 16u && legacy.height == 4u);
    assert(legacy.pixels.bytes == hc_actor_pose_frame_bytes(16u, 4u, 1u));

    /* Xbox preview prefix also opens cleanly and rejects team lookups. */
    HcActorColorBank preview;
    assert(hc_actor_color_preview_open(buf, preview_bytes, &preview) == HC_OK);
    HcActorPoseSprite ps;
    assert(hc_actor_pose_sprite(&preview, HC_XBOX, 0, false, HC_ACTOR_POSE_FIRE, &ps) == HC_OK);
    assert(hc_actor_pose_sprite(&preview, HC_XBOX, 0, true, 0, &ps) == HC_MISSING_SOURCE);
    assert(hc_actor_pose_sprite(&preview, HC_PC, 0, false, 0, &ps) == HC_INVALID_ARGUMENT);
    assert(hc_actor_pose_sprite(&bank, HC_XBOX, HC_MENU_COLORS, false, 0, &ps) == HC_INVALID_ARGUMENT);
    assert(hc_actor_pose_sprite(&bank, HC_XBOX, HC_ACTOR_TEAM_COLORS, true, 0, &ps) == HC_INVALID_ARGUMENT);
    assert(hc_actor_pose_sprite(&bank, HC_XBOX, 0, false, HC_ACTOR_MAX_POSES, &ps) == HC_INVALID_ARGUMENT);

    free(buf);
}

static void verify_file(const char *path, uint16_t expected_version, uint8_t expected_poses) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 0);
    rewind(fp);
    uint8_t *buf = malloc((size_t)sz);
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);

    HcActorColorBank bank;
    assert(hc_actor_color_bank_open(buf, (size_t)sz, &bank) == HC_OK);
    assert(bank.version == expected_version);
    assert(bank.pose_count == expected_poses);
    for (unsigned ed = 0; ed < 2u; ++ed) {
        for (unsigned p = 0; p < expected_poses; ++p) {
            HcActorPoseSprite ps;
            assert(hc_actor_pose_sprite(&bank, (HcEdition)ed, 0, false, (uint8_t)p, &ps) == HC_OK);
            assert(hc_actor_pose_sprite(&bank, (HcEdition)ed, 1, true, (uint8_t)p, &ps) == HC_OK);
        }
    }
    free(buf);
}

int main(int argc, char **argv) {
    test_header_validation();
    test_v2_bank_and_team_sprites();
    test_v3_clut4_bank();
    if (argc == 3) {
        verify_file(argv[1], 3u, HC_ACTOR_MAX_POSES);
        verify_file(argv[2], 2u, 1u);
    }
    return 0;
}
