"""Apply the winding correction to the pinned Saturn renderer."""


def winding_fix(source, path):
    """Keep a negative-area quad only if either component triangle faces forward."""
    data = source.read_bytes()
    newline = b"\r\n" if b"\r\n" in data else b"\n"
    # The second area is cross minus tri. Zero area cannot make the quad visible.
    second_triangle = br'cmp/ge r0, r12\n"                  /* the triangle 0 2 3 faces the camera: area of the quad >= area of 0 1 2 */'
    assembly = newline.join([br'cmp/pz r0\n"', br'"    bt 3f\n"', b'"    ' + second_triangle])
    changes = (
        (b"if (tri >= 0 || cross >= tri)", b"if (tri > 0 || cross > tri)"),
        (assembly, assembly.replace(b"cmp/pz", b"cmp/pl").replace(b"cmp/ge", b"cmp/gt").replace(b">=", b">")),
    )
    for old, new in changes:
        if data.count(old) != 1:
            raise ValueError("Triangle winding fix does not match the pinned renderer")
        data = data.replace(old, new)
    path.write_bytes(data)
    return path
