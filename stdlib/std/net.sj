import "std/net" as native

export fn listen(port) {
    return native.listen(port)
}

export fn connect(port) {
    return native.connect(port)
}

export fn accept(listener) {
    return native.accept(listener)
}

export fn read(socket, ...size) {
    return native.read(socket, ...size)
}

export fn write(socket, bytes) {
    return native.write(socket, bytes)
}

export fn close(socket) {
    return native.close(socket)
}

export fn error(socket) {
    return native.error(socket)
}

export fn port(socket) {
    return native.port(socket)
}

export fn watch(socket, mask) {
    return native.watch(socket, mask)
}

export fn wait(timeout_ms) {
    return native.wait(timeout_ms)
}

export fn ready(index) {
    return native.ready(index)
}

export fn tcp_listen(port) {
    return native.tcp_listen(port)
}

export fn tcp_connect(port) {
    return native.tcp_connect(port)
}

export fn sock_accept(listener) {
    return native.sock_accept(listener)
}

export fn sock_read(socket, ...size) {
    return native.sock_read(socket, ...size)
}

export fn sock_write(socket, bytes) {
    return native.sock_write(socket, bytes)
}

export fn sock_close(socket) {
    return native.sock_close(socket)
}

export fn sock_error(socket) {
    return native.sock_error(socket)
}

export fn sock_port(socket) {
    return native.sock_port(socket)
}

export fn net_watch(socket, mask) {
    return native.net_watch(socket, mask)
}

export fn net_wait(timeout_ms) {
    return native.net_wait(timeout_ms)
}

export fn net_ready(index) {
    return native.net_ready(index)
}
