# Gives xdma_1 in design_1 four H2C and four C2H channels, shared out between
# the SFP ports as TX queues (nic_regs TX channel mask) and RX queues (nic_regs
# RSS ctrl channel mask), and makes the new channel ports external on
# design_1_wrapper.
#
# Run from the Tcl console with the nic project open:
#   source /share/25G-FPGA-NIC/top/scripts/xdma_channels.tcl

set num_h2c 4
set num_c2h 4

open_bd_design [get_files design_1.bd]

set_property -dict [list \
  CONFIG.xdma_rnum_chnl $num_h2c \
  CONFIG.xdma_wnum_chnl $num_c2h \
] [get_bd_cells xdma_1]

for {set i 1} {$i < $num_h2c} {incr i} {
  if {[get_bd_intf_ports -quiet M_AXIS_H2C_${i}_0] eq ""} {
    make_bd_intf_pins_external [get_bd_intf_pins xdma_1/M_AXIS_H2C_${i}]
  }
}

for {set i 1} {$i < $num_c2h} {incr i} {
  if {[get_bd_intf_ports -quiet S_AXIS_C2H_${i}_0] eq ""} {
    make_bd_intf_pins_external [get_bd_intf_pins xdma_1/S_AXIS_C2H_${i}]
  }
  # External slave ports do not inherit these from xdma_1; match S_AXIS_C2H_0_0.
  set_property -dict [list \
    CONFIG.FREQ_HZ         {250000000} \
    CONFIG.HAS_TKEEP       {1} \
    CONFIG.HAS_TLAST       {1} \
    CONFIG.HAS_TREADY      {1} \
    CONFIG.HAS_TSTRB       {0} \
    CONFIG.TDATA_NUM_BYTES {32} \
    CONFIG.TDEST_WIDTH     {0} \
    CONFIG.TID_WIDTH       {0} \
    CONFIG.TUSER_WIDTH     {0} \
  ] [get_bd_intf_ports S_AXIS_C2H_${i}_0]
}

validate_bd_design
save_bd_design
generate_target all [get_files design_1.bd]
make_wrapper -files [get_files design_1.bd] -top -force

puts "xdma_1 now has $num_h2c H2C and $num_c2h C2H channels"
