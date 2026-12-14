; The tag has already been checked in frame.cpp. The active member may
; initialize only part of the payload (e.g. bool or Vector3). Transfer the
; remaining bits without interpreting them as a single arithmetic value.
define void @godot_llvm_inline_copy(ptr %dst, ptr %src) alwaysinline {
  %payload = load b128, ptr %src, align 1
  store b128 %payload, ptr %dst, align 1
  ret void
}
