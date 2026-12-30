import "std/url" as native

export fn encode(text) {
    return native.encode(text)
}

export fn decode(text) {
    return native.decode(text)
}

export fn url_encode(text) {
    return native.url_encode(text)
}

export fn url_decode(text) {
    return native.url_decode(text)
}
