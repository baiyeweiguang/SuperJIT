import { selectOrders } from "./tools.sj"
const result = selectOrders(input.rows, input.minCents)
print(json_stringify(result))
return result
