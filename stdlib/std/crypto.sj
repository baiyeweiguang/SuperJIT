import "std/crypto" as native

export fn sha256_hex(input) {
    return native.sha256_hex(input)
}

export fn md5_hex(input) {
    return native.md5_hex(input)
}

export fn random_bytes(size) {
    return native.random_bytes(size)
}

export fn base64_encode(bytes) {
    return native.base64_encode(bytes)
}

export fn base64_decode(text) {
    return native.base64_decode(text)
}
