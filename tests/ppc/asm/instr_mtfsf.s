test_mtfsf_field_7_sets_the_rounding_mode:
  #_ MEMORY_IN 10001000 00000000 00000001 00000000 00000000
  #_ REGISTER_IN r3 0x10001000
  lfd f1, 0(r3)
  mtfsf 1, f1
  mffs f2
  stfd f2, 8(r3)
  ld r4, 8(r3)
  li r5, 0
  std r5, 0(r3)
  lfd f1, 0(r3)
  mtfsf 255, f1
  blr
  #_ REGISTER_OUT r4 0x1

test_mtfsf_field_0_keeps_the_rounding_mode:
  #_ MEMORY_IN 10001000 00000000 00000001 00000000 00000000
  #_ REGISTER_IN r3 0x10001000
  lfd f1, 0(r3)
  mtfsf 128, f1
  mffs f2
  stfd f2, 8(r3)
  ld r4, 8(r3)
  blr
  #_ REGISTER_OUT r4 0x0
