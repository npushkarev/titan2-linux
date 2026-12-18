#!/usr/bin/env python3
"""Host tests for t2-conn-plat.c against the vendor sources: the write list must be exactly what the MT6637 path writes in
RC mode, every address must belong to a connectivity rail, and the rail and bus tables must match the vendor's. The list
guards the PMIC that holds the root disk's rails, so a difference here stops before anything reaches the phone.
    T2_VENDOR_SOURCES=platform-driver/.cache/vendor-sources python3 -I -B tests/test_plat.py"""
import os
import pathlib
import re
import unittest

HERE = pathlib.Path(__file__).resolve().parent
PLAT = (HERE.parent / 't2-conn-plat.c').read_text()
vendor = None
for candidate in (os.environ.get('T2_VENDOR_SOURCES'), HERE.parents[4] / 'vendor-sources',
                  HERE.parents[2] / '.cache/vendor-sources'):
    if candidate and pathlib.Path(candidate, 'device-modules').is_dir():
        vendor = pathlib.Path(candidate)
        break

# The SID 4 registers the kernel reads for the UFS rails, cap2_mt6363_ufs_readable() in pmif-cap2-ram-read.h.
UFS_READS = {0x000b, 0x0036, 0x1c23, 0x1b40, 0x1b4b, 0x1c31, 0x1f91, 0x1f92}
# The vendor's writes that only its legacy, non-RC branches make. This module refuses to load outside RC mode.
LEGACY_NAMES = re.compile(r'_HW0_|VANT18_SW_OP_EN')
# The 6637 path: mt6878_pmic.c's ops table for it, and the two helpers those functions call.
PATH_FUNCTIONS = ('consys_plt_pmic_common_power_ctrl_mt6878', 'consys_plt_pmic_common_power_low_power_mode_mt6878',
                  'consys_pmic_vcn33_1_power_ctl_mt6878_rc', 'consys_pmic_vcn33_2_power_ctl_mt6878_rc',
                  'consys_pmic_vant18_power_ctl_mt6878')


def defines(text):
    """Every #define of an address or a mask, with one level of aliases resolved."""
    values = {}
    for name, value in re.findall(r'(?m)^#define\s+(\w+)\s+\(?(0x[0-9a-fA-F]+|\w+)\)?\s*(?:/\*.*\*/)?\s*$', text):
        if value.startswith('0x'):
            values[name] = int(value, 16)
        elif value in values:
            values[name] = values[value]
    return values


def plat_defines():
    return defines(PLAT)


def array(name):
    body = re.search(r'%s\[\] = \{(.*?)\};' % name, PLAT, re.S).group(1)
    body = re.sub(r'/\*.*?\*/', '', body, flags=re.S)
    known = plat_defines()
    out = []
    for item in re.findall(r'\w+', body):
        out.append(int(item, 16) if item.startswith('0x') else known[item])
    return out


@unittest.skipUnless(vendor, 'vendor sources not found: set T2_VENDOR_SOURCES')
class AgainstVendor(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        c = vendor / 'external-modules/connectivity/conninfra/conn_drv/connv2/platform/mt6878'
        d = vendor / 'device-modules/include/linux/regulator'
        cls.pmic_c = (c / 'mt6878_pmic.c').read_text()
        cls.names = defines((c / 'include/mt6878_pmic.h').read_text())
        cls.h63 = defines((d / 'mt6363-regulator.h').read_text())
        cls.h69 = defines((d / 'mt6369-regulator.h').read_text())
        cls.scpsys = (vendor / 'device-modules/drivers/soc/mediatek/mtk-scpsys-mt6878.c').read_text()

    def function(self, name):
        start = re.search(r'(?m)^(?:static )?int %s\(.*\)\n\{' % name, self.pmic_c)
        self.assertIsNotNone(start, name)
        end = self.pmic_c.index('\n}\n', start.end())
        return self.pmic_c[start.end():end]

    def expected(self, prefix):
        names = set()
        for function in PATH_FUNCTIONS:
            names.update(re.findall(r'regmap_update_bits\(r\d?,\s*(%s\w+)' % prefix, self.function(function)))
        self.assertTrue(names)
        return {self.names[n] for n in names if not LEGACY_NAMES.search(n)}

    def test_mt6363_list_is_exactly_the_vendor_path_and_the_rails(self):
        rails = {self.h63['MT6363_RG_LDO_VRFIO18_EN_ADDR'], self.h63['MT6363_RG_VRFIO18_VOSEL_ADDR'],
                 self.h63['MT6363_RG_LDO_VCN13_EN_ADDR']}
        self.assertEqual(set(array('mt6363_writes')), self.expected('MT6363_RG') | rails)

    def test_mt6369_list_is_exactly_the_vendor_path_and_the_rails(self):
        # VCN33_1 is set to 3.3 V at probe. VANT18 is switched by the RC lines, so its enable bit is not here.
        rails = {self.h69['MT6369_RG_LDO_VCN33_1_EN_ADDR'], self.h69['MT6369_RG_VCN33_1_VOSEL_ADDR'],
                 self.h69['MT6369_RG_LDO_VCN33_2_EN_ADDR']}
        self.assertEqual(set(array('mt6369_writes')), self.expected('MT6369_RG') | rails)

    def test_every_mt6363_address_is_named_for_vrfio18_or_vcn13_and_for_nothing_else(self):
        allowed = set(array('mt6363_writes'))
        everything = dict(self.names)
        everything.update(self.h63)
        for name, value in everything.items():
            if value in allowed and name.startswith('MT6363') and name.endswith(('_ADDR', '_HW_LP_MODE', '_OP_EN0')):
                self.assertRegex(name, 'VRFIO18|VCN13', 'write list address %04x is also %s' % (value, name))

    def test_no_mt6363_address_touches_ufs_or_the_vcn13_voltage(self):
        allowed = set(array('mt6363_writes'))
        self.assertFalse(allowed & UFS_READS)
        self.assertNotIn(self.h63['MT6363_RG_VCN13_VOSEL_ADDR'], allowed)
        ufs = {v for n, v in self.h63.items() if 'UFS' in n and n.endswith('_ADDR')}
        self.assertTrue(ufs)
        self.assertFalse(allowed & ufs)

    def test_mt6369_stays_off_the_codec_and_motor_registers(self):
        codec = {r for r in array('mt6369_writes') if 0x0023 <= r <= 0x002d or 0x00c7 <= r <= 0x00d3 or 0x2300 <= r <= 0x27ff}
        self.assertFalse(codec)
        self.assertFalse({0x1bc1, 0x1d99} & set(array('mt6369_writes')))

    def test_rails_use_the_vendor_tables(self):
        c = vendor / 'device-modules/drivers/regulator'
        t63 = (c / 'mt6363-regulator.c').read_text()
        t69 = (c / 'mt6369-regulator.c').read_text()
        for mine, text, theirs in (('mt6363_table1', t63, 'ldo_volt_table1'), ('table_ldo18', t63, 'ldo_volt_table3'),
                                   ('mt6369_table2', t69, 'ldo_volt_table2'), ('table_ldo18', t69, 'ldo_volt_table3')):
            vendor_table = re.search(r'%s\[\] = \{(.*?)\};' % theirs, text, re.S).group(1)
            my_table = re.search(r'%s\[\] = \{(.*?)\};' % mine, PLAT, re.S).group(1)
            self.assertEqual(re.findall(r'\d+', my_table), re.findall(r'\d+', vendor_table), mine)
        self.assertNotIn('1350000', re.search(r'mt6363_table1\[\] = \{(.*?)\};', PLAT, re.S).group(1))

    def test_rail_registers_match_the_vendor_headers(self):
        known = plat_defines()
        for mine, theirs, table in (('VRFIO18_EN', 'MT6363_RG_LDO_VRFIO18_EN_ADDR', self.h63),
                                    ('VRFIO18_VOSEL', 'MT6363_RG_VRFIO18_VOSEL_ADDR', self.h63),
                                    ('VRFIO18_MON', 'MT6363_LDO_VRFIO18_HW_LP_MODE', self.h63),
                                    ('VCN13_EN', 'MT6363_RG_LDO_VCN13_EN_ADDR', self.h63),
                                    ('VCN13_VOSEL', 'MT6363_RG_VCN13_VOSEL_ADDR', self.h63),
                                    ('VCN13_MON', 'MT6363_LDO_VCN13_HW_LP_MODE', self.h63),
                                    ('VCN33_1_EN', 'MT6369_RG_LDO_VCN33_1_EN_ADDR', self.h69),
                                    ('VCN33_1_VOSEL', 'MT6369_RG_VCN33_1_VOSEL_ADDR', self.h69),
                                    ('VCN33_2_EN', 'MT6369_RG_LDO_VCN33_2_EN_ADDR', self.h69),
                                    ('VCN33_2_VOSEL', 'MT6369_RG_VCN33_2_VOSEL_ADDR', self.h69),
                                    ('VANT18_EN', 'MT6369_RG_LDO_VANT18_EN_ADDR', self.h69),
                                    ('VANT18_VOSEL', 'MT6369_RG_VANT18_VOSEL_ADDR', self.h69)):
            self.assertEqual(known[mine], table[theirs], mine)

    def test_pccif_gates_match_the_clock_table(self):
        clocks = (vendor / 'device-modules/drivers/clk/mediatek/clk-mt6878-bus.c').read_text()
        known = plat_defines()
        status = re.search(r'ifrao3_cg_regs = \{.*?\.sta_ofs = (0x\w+)', clocks, re.S).group(1)
        self.assertEqual(int(status, 16), known['IFRAO3_STA'])
        for clock, gate in (('CCIF5_MD', 'GATE_CCIF5_MD'), ('CCIF4_MD', 'GATE_CCIF4_MD')):
            bit = re.search(r'GATE_IFRAO3\(CLK_IFRAO_%s,.*?,\s*"\w+"/\* parent \*/, (\d+)\)' % clock, clocks, re.S).group(1)
            self.assertEqual(int(bit), int(re.search(r'#define %s (\d+)' % gate, PLAT).group(1)), clock)

    def test_bus_steps_follow_the_scpsys_conn_entry(self):
        entry = re.search(r'\[MT6878_POWER_DOMAIN_CONN\] = \{(.*?)\.caps', self.scpsys, re.S).group(1)
        self.assertIn('.ctl_offs = 0xE04', entry)
        masks = {name: int(bit) for name, bit in
                 re.findall(r'#define (MT6878_TOP_AXI_PROT_EN_\w+_CONN\w*)\s+\(BIT\((\d+)\)\)', self.scpsys)}
        theirs = [(int(s, 16), int(c, 16), int(t, 16), 1 << masks[m]) for s, c, _, t, m in
                  re.findall(r'BUS_PROT_IGN\(IFR_TYPE, (0x\w+), (0x\w+), (0x\w+), (0x\w+),\s*(\w+)\)', entry)]
        table = re.search(r'bus_steps\[\] = \{(.*?)\n\};', PLAT, re.S).group(1)
        mine = [(int(s, 16), int(c, 16), int(t, 16), 1 << int(b)) for s, c, t, b in
                re.findall(r'\{ (0x\w+), (0x\w+), (0x\w+), BIT\((\d+)\), \w+ \}', table)]
        self.assertEqual(len(mine), 4)
        self.assertEqual(mine, theirs)


class Module(unittest.TestCase):
    def test_lists_have_no_ranges_and_no_duplicates(self):
        for name in ('mt6363_writes', 'mt6369_writes'):
            values = array(name)
            self.assertEqual(len(values), len(set(values)), name)
            self.assertLess(len(values), 30, name)

    def test_the_mt6685_has_one_register_to_read_and_none_to_write(self):
        self.assertEqual(array('mt6685_reads'), [0x07f4])
        self.assertIn('{ SID_MT6685, "mt6685", NULL, mt6685_reads, 0,', PLAT)

    def test_it_takes_the_controller_lock_and_stops_after_a_failure(self):
        self.assertIn('raw_spin_lock_irqsave(&cap2->lock, flags)', PLAT)
        self.assertIn('WRITE_ONCE(stopped, true)', PLAT)
        self.assertIn('cap2->io_context == cap2', PLAT)
        self.assertIn('.fast_io = true', PLAT)

    def test_all_five_names_the_vendor_looks_up_are_registered(self):
        for name in ('mt6363_vrfio18', 'mt6363_vcn13', 'mt6369_vcn33_1', 'mt6369_vcn33_2', 'mt6369_vant18'):
            self.assertIn('RAIL("%s"' % name, PLAT)
        self.assertNotIn('boot_on', PLAT)
        self.assertNotIn('always_on', PLAT)
        self.assertNotIn('apply_uV', PLAT)

    def test_the_domain_starts_off_and_refuses_cut_rails(self):
        self.assertIn('pm_genpd_init(&conn_domain, NULL, true)', PLAT)
        self.assertIn('rails are off', PLAT)

    def test_a_failed_power_off_refuses_the_next_power_on(self):
        off = re.search(r'static int conn_power_off.*?\n\}', PLAT, re.S).group(0)
        on = re.search(r'static int conn_power_on.*?\n\}', PLAT, re.S).group(0)
        self.assertIn('conn_broken = true', off)
        self.assertNotIn('return ret', off)
        self.assertLess(on.index('conn_broken'), on.index('writel'))

    def test_only_the_voltages_stock_asks_for(self):
        for name, volts in (('mt6363_vrfio18', 1700000), ('mt6369_vcn33_1', 3300000)):
            rail = re.search(r'RAIL\("%s".*?\)' % name, PLAT, re.S).group(0)
            self.assertIn('%d, %d' % (volts, volts), rail)


if __name__ == '__main__':
    unittest.main()
