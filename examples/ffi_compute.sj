// Run with ./sj --root . --allow ffi examples/ffi_compute.sj
extern fn invoice_total(qty: i32, price: f64, rate: f64): f64 from "build/compute.so"
print(invoice_total(3i32, 10.0, 0.125))
