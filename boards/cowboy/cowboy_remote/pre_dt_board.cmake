# Same as the nRF52 DK boards: power, clock and bprot share an address.
list(APPEND EXTRA_DTC_FLAGS "-Wno-unique_unit_address_if_enabled")
