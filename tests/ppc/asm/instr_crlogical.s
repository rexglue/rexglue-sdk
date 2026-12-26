test_crlogical_crnot:
  #_ REGISTER_IN cr 0x00000000
  crnot 4, 1
  blr
  #_ REGISTER_OUT cr 0x08000000

test_crlogical_crnot_of_a_set_bit:
  #_ REGISTER_IN cr 0x48000000
  crnot 4, 1
  blr
  #_ REGISTER_OUT cr 0x40000000

test_crlogical_crclr:
  #_ REGISTER_IN cr 0xFFFFFFFF
  crclr 4
  blr
  #_ REGISTER_OUT cr 0xF7FFFFFF

test_crlogical_crset:
  #_ REGISTER_IN cr 0x00000000
  crset 4
  blr
  #_ REGISTER_OUT cr 0x08000000

test_crlogical_crmove:
  #_ REGISTER_IN cr 0x40000000
  crmove 4, 1
  blr
  #_ REGISTER_OUT cr 0x48000000
