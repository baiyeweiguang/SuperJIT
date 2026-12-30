import "std/time" as native

export fn now_ms() {
    return native.now_ms()
}

export fn now_us() {
    return native.now_us()
}

export fn monotonic_ms() {
    return native.monotonic_ms()
}

export fn sleep_ms(milliseconds) {
    return native.sleep_ms(milliseconds)
}
