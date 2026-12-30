import "std/json" as native

export fn parse(text) {
    return native.parse(text)
}

export fn stringify(value) {
    return native.stringify(value)
}

export fn stringify_exact(value) {
    return native.stringify_exact(value)
}

export fn json_parse(text) {
    return native.json_parse(text)
}

export fn json_stringify(value) {
    return native.json_stringify(value)
}

export fn json_stringify_exact(value) {
    return native.json_stringify_exact(value)
}
