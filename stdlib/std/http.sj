import "std/http" as native

export fn get(url, ...options) {
    return native.get(url, ...options)
}

export fn post(url, body, ...options) {
    return native.post(url, body, ...options)
}

export fn get_timeout(url, timeout_ms) {
    return native.get_timeout(url, timeout_ms)
}

export fn post_timeout(url, body, timeout_ms) {
    return native.post_timeout(url, body, timeout_ms)
}

export fn http_get(url, ...options) {
    return native.http_get(url, ...options)
}

export fn http_post(url, body, ...options) {
    return native.http_post(url, body, ...options)
}
