import "std/fs" as native

export fn read(path) {
    return native.read(path)
}

export fn write(path, bytes) {
    return native.write(path, bytes)
}

export fn append(path, bytes) {
    return native.append(path, bytes)
}

export fn stat(path) {
    return native.stat(path)
}

export fn list(path) {
    return native.list(path)
}

export fn exists(path) {
    return native.exists(path)
}

export fn mkdir(path) {
    return native.mkdir(path)
}

export fn rmdir(path) {
    return native.rmdir(path)
}

export fn remove(path) {
    return native.remove(path)
}

export fn rename(source, destination) {
    return native.rename(source, destination)
}

export fn read_file(path) {
    return native.read_file(path)
}

export fn write_file(path, bytes) {
    return native.write_file(path, bytes)
}

export fn append_file(path, bytes) {
    return native.append_file(path, bytes)
}

export fn file_stat(path) {
    return native.file_stat(path)
}

export fn list_dir(path) {
    return native.list_dir(path)
}

export fn path_exists(path) {
    return native.path_exists(path)
}

export fn make_dir(path) {
    return native.make_dir(path)
}

export fn remove_dir(path) {
    return native.remove_dir(path)
}

export fn remove_file(path) {
    return native.remove_file(path)
}

export fn rename_file(source, destination) {
    return native.rename_file(source, destination)
}
