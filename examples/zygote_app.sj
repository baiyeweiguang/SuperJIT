let calls = 0
export fn add_task(n) {
    calls += 1
    return {value: n + calls, calls}
}
export fn total(n) {
    let i = 0
    let sum = 0
    while (i < n) {
        sum += i
        i += 1
    }
    return sum
}
