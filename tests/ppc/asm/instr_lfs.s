test_lfs_copies_a_signaling_nan:
  #_ MEMORY_IN 10001000 FF800001 00000000 00000000 00000000
  #_ REGISTER_IN r3 0x10001000
  lfs f1, 0(r3)
  stfs f1, 4(r3)
  stfd f1, 8(r3)
  ld r4, 8(r3)
  blr
  #_ REGISTER_OUT r4 0xFFF0000020000000
  #_ MEMORY_OUT 10001000 FF800001 FF800001

test_lfs_indexed_update_copies_a_signaling_nan:
  #_ MEMORY_IN 10001000 7F800001 00000000
  #_ REGISTER_IN r3 0x10001000
  #_ REGISTER_IN r4 0x0
  #_ REGISTER_IN r5 0x4
  lfsux f1, r3, r4
  stfsux f1, r3, r5
  blr
  #_ REGISTER_OUT r3 0x10001004
  #_ MEMORY_OUT 10001000 7F800001 7F800001
