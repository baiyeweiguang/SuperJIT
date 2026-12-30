import "std/kmp" as native

export fn count(text, pattern) {
    return native.count(text, pattern)
}

export fn search(text, pattern) {
    return native.search(text, pattern)
}

export fn search_from(text, pattern, offset) {
    return native.search_from(text, pattern, offset)
}

export fn kmp_prefix(pattern) {
    return native.kmp_prefix(pattern)
}

export fn bytes_of(text) {
    return native.bytes_of(text)
}

export fn build_prefix_bytes(pattern) {
    return native.build_prefix_bytes(pattern)
}

export fn search_bytes(text, pattern, table) {
    return native.search_bytes(text, pattern, table)
}

export fn count_bytes(text, pattern, table) {
    return native.count_bytes(text, pattern, table)
}

export fn search_bytes_from(text, pattern, table, offset) {
    return native.search_bytes_from(text, pattern, table, offset)
}

export fn prefix_function(pattern) {
    return native.prefix_function(pattern)
}

export fn kmp_count(text, pattern) {
    return native.kmp_count(text, pattern)
}

export fn kmp_search(text, pattern) {
    return native.kmp_search(text, pattern)
}

export fn kmp_search_from(text, pattern, offset) {
    return native.kmp_search_from(text, pattern, offset)
}

export fn kmp_bytes(text) {
    return native.kmp_bytes(text)
}

export fn kmp_build(pattern) {
    return native.kmp_build(pattern)
}

export fn kmp_search_bytes(text, pattern, table) {
    return native.kmp_search_bytes(text, pattern, table)
}

export fn kmp_count_bytes(text, pattern, table) {
    return native.kmp_count_bytes(text, pattern, table)
}

export fn kmp_search_bytes_from(text, pattern, table, offset) {
    return native.kmp_search_bytes_from(text, pattern, table, offset)
}
