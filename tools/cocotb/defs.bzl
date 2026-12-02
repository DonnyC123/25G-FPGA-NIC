load("@rules_cocotb//cocotb:cocotb_test.bzl", _cocotb_test = "cocotb_test")

def cocotb_test(name, sim_opts = [], **kwargs):
    _cocotb_test(
        name = name,
        sim_opts = sim_opts + select({
            Label("//:waves_verilator"): ["--trace-fst"],
            "//conditions:default": [],
        }),
        **kwargs
    )
