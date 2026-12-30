import "std/path" as native

export fn join(base, ...parts) {
    return native.join(base, ...parts)
}

export fn dirname(path) {
    return native.dirname(path)
}

export fn basename(path) {
    return native.basename(path)
}

export fn extname(path) {
    return native.extname(path)
}

export fn is_absolute(path) {
    return native.is_absolute(path)
}

export fn normalize(path) {
    return native.normalize(path)
}

export fn path_join(base, ...parts) {
    return native.path_join(base, ...parts)
}

export fn path_basename(path) {
    return native.path_basename(path)
}

export fn path_dirname(path) {
    return native.path_dirname(path)
}

export fn path_normalize(path) {
    return native.path_normalize(path)
}

export fn path_extname(path) {
    return native.path_extname(path)
}

export fn path_is_abs(path) {
    return native.path_is_abs(path)
}
