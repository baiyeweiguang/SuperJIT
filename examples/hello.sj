// Arrays, objects and shared field updates.
let nums = [1, 2, 3, 4]
let item = {x: 10, label: "super"}
item.x += nums[2]
print("hello from SuperJIT", item.x, item.label, len(nums), len(item))
