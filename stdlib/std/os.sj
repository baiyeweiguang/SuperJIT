import "std/os" as native

export fn getenv(name) {
    return native.getenv(name)
}

export fn setenv(name, value) {
    return native.setenv(name, value)
}

export fn env() {
    return native.env()
}

export fn cwd() {
    return native.cwd()
}

export fn chdir(path) {
    return native.chdir(path)
}

export fn pid() {
    return native.pid()
}

export fn platform() {
    return native.platform()
}

export fn run(program, ...options) {
    return native.run(program, ...options)
}

export fn run_args(program, argv) {
    return native.run_args(program, argv)
}

export fn run_full(program, argv, options) {
    return native.run_full(program, argv, options)
}

export fn start(program, ...options) {
    return native.start(program, ...options)
}

export fn start_args(program, argv) {
    return native.start_args(program, argv)
}

export fn spawn(program, ...options) {
    return native.spawn(program, ...options)
}

export fn wait(process, ...timeout) {
    return native.wait(process, ...timeout)
}

export fn wait_pid(pid, ...timeout) {
    return native.wait_pid(pid, ...timeout)
}

export fn kill(process, ...signal) {
    return native.kill(process, ...signal)
}

export fn sleep(milliseconds) {
    return native.sleep(milliseconds)
}

export fn fd_read(fd, ...size) {
    return native.fd_read(fd, ...size)
}

export fn fd_write(fd, bytes) {
    return native.fd_write(fd, bytes)
}

export fn fd_close(fd) {
    return native.fd_close(fd)
}

export fn getpid() {
    return native.getpid()
}

export fn getcwd() {
    return native.getcwd()
}

export fn proc_run(program, ...options) {
    return native.proc_run(program, ...options)
}

export fn env_get(name) {
    return native.env_get(name)
}

export fn env_set(name, value) {
    return native.env_set(name, value)
}

export fn env_all() {
    return native.env_all()
}

export fn proc_start(program, ...options) {
    return native.proc_start(program, ...options)
}

export fn proc_spawn(program, ...options) {
    return native.proc_spawn(program, ...options)
}

export fn proc_wait(pid, ...timeout) {
    return native.proc_wait(pid, ...timeout)
}

export fn proc_wait_handle(process, ...timeout) {
    return native.proc_wait_handle(process, ...timeout)
}

export fn proc_kill_handle(process, ...signal) {
    return native.proc_kill_handle(process, ...signal)
}
