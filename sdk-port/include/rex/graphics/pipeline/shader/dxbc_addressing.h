// Bounds checks for translated guest-relative accesses. Preserve the signed
// address register until AFTER adding the operand's base register number.
#pragma once

#include <rex/graphics/format/dxbc.h>

namespace rex::graphics::dxbc {

// scratch.x receives a safe index and scratch.y the original bounds predicate.
// An unsigned comparison also rejects negative effective indices. Clamping the
// address register itself would corrupt valid accesses such as c[92 + (-1)].
inline Index EmitBoundedRelativeAddress(Assembler& assembler, uint32_t scratch,
                                        const Src& relative_address, uint32_t base,
                                        uint32_t count) {
  assert_not_zero(count);
  assembler.OpIAdd(Dest::R(scratch, 0b0001), relative_address, Src::LU(base));
  assembler.OpULT(Dest::R(scratch, 0b0010), Src::R(scratch, Src::kXXXX), Src::LU(count));
  // Keep the actual fetch inside the allocation even if the host compiler
  // speculates it before applying the bounds predicate.
  assembler.OpUMin(Dest::R(scratch, 0b0001), Src::R(scratch, Src::kXXXX), Src::LU(count - 1));
  return Index(scratch, 0);
}

// Out-of-range reads return zero as an explicit host-safety policy; this does
// not claim to reproduce undocumented Xenos out-of-range behavior. Valid
// effective indices retain the original guest addressing semantics.
inline void EmitBoundedRelativeLoad(Assembler& assembler, uint32_t destination,
                                    uint32_t write_mask, uint32_t scratch,
                                    const Src& relative_address, uint32_t base,
                                    uint32_t count, Src storage) {
  assert_true(destination != scratch);
  const Index index =
      EmitBoundedRelativeAddress(assembler, scratch, relative_address, base, count);
  if (storage.type_ == OperandType::kConstantBuffer) {
    storage.index_3d_ = index;
  } else {
    assert_true(storage.type_ == OperandType::kIndexableTemp);
    storage.index_2d_ = index;
  }
  assembler.OpMov(Dest::R(destination, write_mask), storage);
  assembler.OpMovC(Dest::R(destination, write_mask), Src::R(scratch, Src::kYYYY),
                   Src::R(destination), Src::LU(0));
}

// The caller may emit several masked writes and must close this block with
// OpEndIf. Using both a bounded address and a predicate protects the host array
// without redirecting an invalid guest write to its final valid element.
inline Index EmitBoundedRelativeStoreBegin(Assembler& assembler, uint32_t scratch,
                                           const Src& relative_address, uint32_t base,
                                           uint32_t count) {
  const Index index =
      EmitBoundedRelativeAddress(assembler, scratch, relative_address, base, count);
  assembler.OpIf(true, Src::R(scratch, Src::kYYYY));
  return index;
}

}  // namespace rex::graphics::dxbc
