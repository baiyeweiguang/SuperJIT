import "std/map" as native

export fn create(...pairs) {
    return native.create(...pairs)
}

export fn get(obj, key) {
    return native.get(obj, key)
}

export fn has(obj, key) {
    return native.has(obj, key)
}

export fn delete(obj, key) {
    return native.delete(obj, key)
}

export fn set(obj, key, value) {
    return native.set(obj, key, value)
}

export fn keys(obj) {
    return native.keys(obj)
}

export fn values(obj) {
    return native.values(obj)
}

export fn new_map(...pairs) {
    return native.new_map(...pairs)
}

export fn remove(obj, key) {
    return native.remove(obj, key)
}

export fn map(...pairs) {
    return native.map(...pairs)
}

export fn map_get(obj, key) {
    return native.map_get(obj, key)
}

export fn map_has(obj, key) {
    return native.map_has(obj, key)
}

export fn map_delete(obj, key) {
    return native.map_delete(obj, key)
}

export fn map_set(obj, key, value) {
    return native.map_set(obj, key, value)
}

export fn map_keys(obj) {
    return native.map_keys(obj)
}

export fn map_values(obj) {
    return native.map_values(obj)
}
