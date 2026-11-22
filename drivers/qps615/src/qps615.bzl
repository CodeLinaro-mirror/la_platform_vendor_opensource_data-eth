load("@rules_pkg//pkg:install.bzl", "pkg_install")
load("@rules_pkg//pkg:mappings.bzl", "pkg_files", "strip_prefix")
load("//build/kernel/kleaf:kernel.bzl", "ddk_module")

def define_qps615():
    sources = [
        "tc956xmac_main.c",
        "tc956xmac_ethtool.c",
        "tc956xmac_mdio.c",
        "mmc_core.c",
        "tc956xmac_hwtstamp.c",
        "tc956xmac_ptp.c",
        "tc956x_xpcs.c",
        "tc956x_pma.c",
        "hwif.c",
        "tc956xmac_tc.c",
        "dwxgmac2_core.c",
        "dwxgmac2_descs.c",
        "dwxgmac2_dma.c",
        "tc956x_pci.c",
        "tc956x_msigen.c",
        "tc956x_pcie_logstat.c",
        "tc956x_pf_rsc_mng.c",
        "tc956x_qcom.c",
    ] + native.glob(["*.h"])

    for variant in ["defconfig", "debug-defconfig"]:
        target = "kalama-le_{}".format(variant)
        module = "{}_qps615".format(target)
        native_kernel = "kalama-le_kernel_aarch64_le"
        if variant == "debug-defconfig":
            native_kernel += "_debug"
        runtime_files = []
        for dependency, output_group in [
            ("ptp", "drivers/ptp/ptp.ko"),
            ("pps_core", "drivers/pps/pps_core.ko"),
            ("sign_file", "scripts/sign-file"),
        ]:
            dependency_target = module + "_" + dependency
            native.filegroup(
                name = dependency_target,
                srcs = ["//soc-repo:" + native_kernel],
                output_group = output_group,
            )
            runtime_files.append(":" + dependency_target)
        ddk_module(
            name = module,
            out = "tc956x_pcie_eth.ko",
            srcs = sources,
            includes = ["."],
            copts = [
                "-DSYSTEM_IS_64",
                "-DTC956X",
                "-DTC956X_ETH1",
                "-DCONFIG_TC956X_PLATFORM_SUPPORT",
                "-DFIRMWARE_NAME=\"qps615_fw.bin\"",
                "-DTC956X_SRIOV_PF",
                "-DTC956X_AUTOMOTIVE_CONFIG",
                "-Wmissing-prototypes",
            ],
            deps = ["//soc-repo:all_headers"],
            kernel_build = "//soc-repo:{}_base_kernel".format(target),
        )
        pkg_files(
            name = module + "_dist_files",
            srcs = [":" + module] + runtime_files,
            strip_prefix = strip_prefix.files_only(),
        )
        pkg_install(
            name = module + "_dist",
            srcs = [":" + module + "_dist_files"],
            destdir = "out/qps615/{}".format(variant),
        )
