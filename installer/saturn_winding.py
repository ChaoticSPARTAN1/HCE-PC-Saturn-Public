"""Apply winding and 3D clipping stability fixes to the pinned Saturn renderer."""


def _lines(newline, *parts):
    return newline.join(parts)


def winding_fix(source, path):
    """Apply verified triangle winding, clipping overflow, guard-band, and sliver fixes."""
    data = source.read_bytes()
    newline = b"\r\n" if b"\r\n" in data else b"\n"

    # 1. Winding fix: the second area is cross minus tri; zero area cannot make a quad visible.
    second_triangle = br'cmp/ge r0, r12\n"                  /* the triangle 0 2 3 faces the camera: area of the quad >= area of 0 1 2 */'
    assembly = newline.join([br'cmp/pz r0\n"', br'"    bt 3f\n"', b'"    ' + second_triangle])

    # 2. Tighten default guard band from 512 px to 192 px so unclipped VDP1 quads do not tear.
    guard_old = b"int                                         __jo_3d_guard_band = JO_3D_DEFAULT_GUARD_BAND;"
    guard_new = b"int                                         __jo_3d_guard_band = 192;"

    # 3. Overflow-safe edge interpolation in jo_3d_clip_plane() (prevents da - db and b - a wrap).
    clip_interp_old = _lines(
        newline,
        b"        t = jo_fixed_div(da, da - db);",
        b"        out[count].x = a->x + jo_fixed_mult(b->x - a->x, t);",
        b"        out[count].y = a->y + jo_fixed_mult(b->y - a->y, t);",
        b"        out[count].z = plane == 0 ? near_z : a->z + jo_fixed_mult(b->z - a->z, t);",
        b"        out[count].u = a->u + jo_fixed_mult(b->u - a->u, t);",
        b"        out[count].v = a->v + jo_fixed_mult(b->v - a->v, t);",
    )
    clip_interp_new = _lines(
        newline,
        b"        {",
        b"            long long da64 = (long long)da;",
        b"            long long den64 = da64 - (long long)db;",
        b"            while (den64 > 0x7FFFFFFF)",
        b"            {",
        b"                da64 >>= 1;",
        b"                den64 >>= 1;",
        b"            }",
        b"            t = den64 > 0 ? jo_fixed_div((jo_fixed)da64, (jo_fixed)den64) : 0;",
        b"            if (t < 0)",
        b"                t = 0;",
        b"            else if (t > JO_FIXED_1)",
        b"                t = JO_FIXED_1;",
        b"        }",
        b"        {",
        b"            long long dx = (long long)b->x - a->x;",
        b"            long long dy = (long long)b->y - a->y;",
        b"            long long dz = (long long)b->z - a->z;",
        b"            out[count].x = a->x + ((dx >= -0x7FFFFFFF && dx <= 0x7FFFFFFF) ? jo_fixed_mult((jo_fixed)dx, t) : (jo_fixed_mult((jo_fixed)(dx >> 1), t) << 1));",
        b"            out[count].y = a->y + ((dy >= -0x7FFFFFFF && dy <= 0x7FFFFFFF) ? jo_fixed_mult((jo_fixed)dy, t) : (jo_fixed_mult((jo_fixed)(dy >> 1), t) << 1));",
        b"            out[count].z = plane == 0 ? near_z : a->z + ((dz >= -0x7FFFFFFF && dz <= 0x7FFFFFFF) ? jo_fixed_mult((jo_fixed)dz, t) : (jo_fixed_mult((jo_fixed)(dz >> 1), t) << 1));",
        b"        }",
        b"        out[count].u = a->u + jo_fixed_mult(b->u - a->u, t);",
        b"        out[count].v = a->v + jo_fixed_mult(b->v - a->v, t);",
    )

    # 4. Clip against all 4 side planes after near/far-view clipping, clamp z >= near_z,
    #    and clamp projected clipped coordinates into VDP1 11-bit safe bounds [-1020, 1020].
    clip_sides_old = _lines(
        newline,
        b"    // (the bit of the side of the plane: a shift by a variable is a call of the library of the compiler)",
        b"    for (JO_ZERO(plane), side = JO_3D_CODE_LEFT; plane < 5 && n > 0; ++plane)",
    )
    clip_sides_new = _lines(
        newline,
        b"    if (codes & (JO_3D_CODE_NEAR | JO_3D_CODE_VIEW))",
        b"        sides = JO_3D_CODE_SCREEN;",
        b"    // (the bit of the side of the plane: a shift by a variable is a call of the library of the compiler)",
        b"    for (JO_ZERO(plane), side = JO_3D_CODE_LEFT; plane < 5 && n > 0; ++plane)",
    )

    clip_proj_old = _lines(
        newline,
        b"    // Projection (the vertices are on the screen): the division of the next vertex is computed during the projection",
        b"    jo_fixed_div_start(pd, out[0].z);",
        b"    for (JO_ZERO(i); i < n; ++i)",
        b"    {",
        b"        k = jo_fixed_div_result();",
        b"        if (i + 1 < n)",
        b"            jo_fixed_div_start(pd, out[i + 1].z);",
        b"        out[i].x = JO_3D_WINDOW_CX(w) + jo_fixed_mult_to_int(out[i].x, k);",
        b"        out[i].y = JO_3D_WINDOW_CY(w) + jo_fixed_mult_to_int(out[i].y, k);",
        b"    }",
    )
    clip_proj_new = _lines(
        newline,
        b"    for (JO_ZERO(i); i < n; ++i)",
        b"        if (out[i].z < near_z)",
        b"            out[i].z = near_z;",
        b"    // Projection (the vertices are on the screen): the division of the next vertex is computed during the projection",
        b"    jo_fixed_div_start(pd, out[0].z);",
        b"    for (JO_ZERO(i); i < n; ++i)",
        b"    {",
        b"        k = jo_fixed_div_result();",
        b"        if (i + 1 < n)",
        b"            jo_fixed_div_start(pd, out[i + 1].z);",
        b"        out[i].x = JO_3D_WINDOW_CX(w) + jo_fixed_mult_to_int(out[i].x, k);",
        b"        out[i].y = JO_3D_WINDOW_CY(w) + jo_fixed_mult_to_int(out[i].y, k);",
        b"        if (out[i].x < -1020) out[i].x = -1020;",
        b"        else if (out[i].x > 1020) out[i].x = 1020;",
        b"        if (out[i].y < -1020) out[i].y = -1020;",
        b"        else if (out[i].y > 1020) out[i].y = 1020;",
        b"    }",
    )

    # 5. Guard original vertex reuse in jo_3d_emit_clipped_polygon against guard-band overflow.
    reuse_old = _lines(
        newline,
        b"            if (!(v[k]->zc & (JO_3D_CODE_NEAR | JO_3D_CODE_VIEW)))",
        b"                screen[i].xy = v[k]->xy;",
    )
    reuse_new = _lines(
        newline,
        b"            if (!(v[k]->zc & (JO_3D_CODE_NEAR | JO_3D_CODE_VIEW | JO_3D_CODE_GUARD)))",
        b"                screen[i].xy = v[k]->xy;",
    )

    # 6. Preserve texture orientation on clipped triangles (do not rotate textured triangles via
    #    jo_3d_triangle_order) and skip zero-area degenerate clipped slivers.
    fan_old = _lines(
        newline,
        b"        else",
        b"            jo_3d_triangle_order(screen, 0, first, first + 1, idx);",
        b"        if (gouraud)",
        b"            for (JO_ZERO(i); i < 4; ++i)",
        b"                part[i] = colors[idx[i]];",
        b"        // (not grown: its corners kept by the clipping are the ones of the polygons next to it (see above), its new vertices",
        b"        // are computed from the same edge by them (see jo_3d_clip_plane()), and its parts share their vertices. Grown by 1",
        b"        // pixel, the parts overlapped)",
        b"        if (!jo_3d_emit_polygon_call(ctx, &screen[idx[0]], &screen[idx[1]], &screen[idx[2]], &screen[idx[3]],",
        b"                                gouraud ? part : JO_NULL, p, a, commands, keys, reserved, used, light))",
        b"            return (false);",
    )
    fan_new = _lines(
        newline,
        b"        else if (a->sort & JO_3D_USE_TEXTURE)",
        b"        {",
        b"            idx[0] = 0;",
        b"            idx[1] = first;",
        b"            idx[2] = first + 1;",
        b"            idx[3] = first + 1;",
        b"        }",
        b"        else",
        b"            jo_3d_triangle_order(screen, 0, first, first + 1, idx);",
        b"        {",
        b"            const int px0 = JO_3D_VERTEX_X(&screen[idx[0]]), py0 = JO_3D_VERTEX_Y(&screen[idx[0]]);",
        b"            const int px1 = JO_3D_VERTEX_X(&screen[idx[1]]), py1 = JO_3D_VERTEX_Y(&screen[idx[1]]);",
        b"            const int px2 = JO_3D_VERTEX_X(&screen[idx[2]]), py2 = JO_3D_VERTEX_Y(&screen[idx[2]]);",
        b"            const int px3 = JO_3D_VERTEX_X(&screen[idx[3]]), py3 = JO_3D_VERTEX_Y(&screen[idx[3]]);",
        b"            if ((px2 - px0) * (py3 - py1) - (px3 - px1) * (py2 - py0) == 0 &&",
        b"                (px1 - px0) * (py2 - py0) - (px2 - px0) * (py1 - py0) == 0)",
        b"                continue;",
        b"        }",
        b"        if (gouraud)",
        b"            for (JO_ZERO(i); i < 4; ++i)",
        b"                part[i] = colors[idx[i]];",
        b"        // (not grown: its corners kept by the clipping are the ones of the polygons next to it (see above), its new vertices",
        b"        // are computed from the same edge by them (see jo_3d_clip_plane()), and its parts share their vertices. Grown by 1",
        b"        // pixel, the parts overlapped)",
        b"        if (!jo_3d_emit_polygon_call(ctx, &screen[idx[0]], &screen[idx[1]], &screen[idx[2]], &screen[idx[3]],",
        b"                                gouraud ? part : JO_NULL, p, a, commands, keys, reserved, used, light))",
        b"            return (false);",
    )

    # 7. Compile only the hot 3D transform/draw inner loops at -O2 while the rest of 3d.c stays -Os.
    hot_o2_changes = (
        ("hot O2 transform_point",
         b"void                                        jo_3d_transform_point(const jo_pos3D_fixed * const in, jo_pos3D_fixed *out)",
         b"void __attribute__((optimize(\"O2\")))        jo_3d_transform_point(const jo_pos3D_fixed * const in, jo_pos3D_fixed *out)"),
        ("hot O2 draw_polygons",
         b"static bool                                 jo_3d_draw_polygons(jo_3d_cpu_context * const ctx, const jo_3d_polygon_data * const pdata,",
         b"static bool __attribute__((optimize(\"O2\"))) jo_3d_draw_polygons(jo_3d_cpu_context * const ctx, const jo_3d_polygon_data * const pdata,"),
    )

    changes = (
        ("winding C", b"if (tri >= 0 || cross >= tri)", b"if (tri > 0 || cross > tri)"),
        ("winding asm", assembly, assembly.replace(b"cmp/pz", b"cmp/pl").replace(b"cmp/ge", b"cmp/gt").replace(b">=", b">")),
        ("default guard band", guard_old, guard_new),
        ("clip edge interpolation", clip_interp_old, clip_interp_new),
        ("clip side planes", clip_sides_old, clip_sides_new),
        ("clip projection clamp", clip_proj_old, clip_proj_new),
        ("clip vertex reuse guard", reuse_old, reuse_new),
        ("clip triangle texture orientation and sliver cull", fan_old, fan_new),
    ) + hot_o2_changes
    for label, old, new in changes:
        if data.count(old) != 1:
            raise ValueError(f"Renderer patch '{label}' does not match the pinned renderer")
        data = data.replace(old, new)
    path.write_bytes(data)
    return path
