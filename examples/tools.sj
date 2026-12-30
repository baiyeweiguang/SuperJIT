// Module globals are private to one request.
let inspected = 0

export function selectOrders(rows: array, minCents: int): object {
    const ids = []
    for (const row of rows) {
        inspected++
        if (row.status === "open" && row.cents >= minCents) ids.push(row.id)
    }
    return {ids, inspected}
}
