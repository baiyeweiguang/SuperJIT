#include <stdint.h>

// Build with cc -shared -fPIC examples/ffi_compute.c -o build/compute.so
double invoice_total(int32_t quantity, double unit_price, double tax_rate) {
  return quantity * unit_price * (1.0 + tax_rate);
}
