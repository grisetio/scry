struct Palette {
    let background: Int
    let surface: Int
    let text: Int
    let detail: Int
    let success: Int
    let action: Int
    let border: Int

    init(dark: Bool, increasedContrast: Bool) {
        background = dark ? 0x181B20 : 0xF5F6F8
        surface = dark ? 0x24282E : 0xFFFFFF
        text = dark ? 0xFFFFFF : 0x171C24
        detail = increasedContrast ? text : (dark ? 0xC0C9D3 : 0x495361)
        success = dark ? 0x85E4BD : 0x005339
        action = increasedContrast ? 0x003850 : 0x005078
        border = increasedContrast ? detail : (dark ? 0x44484F : 0xDADEE3)
    }
}
