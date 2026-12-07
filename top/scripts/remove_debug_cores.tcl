open_bd_design [get_files design_1.bd]

set debug_cells [get_bd_cells -quiet {jtag_axi_0 system_ila_0}]
if {[llength $debug_cells] > 0} {
  delete_bd_objs $debug_cells
}

set_property CONFIG.xdma_axilite_slave {false} [get_bd_cells xdma_1]

validate_bd_design
save_bd_design
generate_target all [get_files design_1.bd]
