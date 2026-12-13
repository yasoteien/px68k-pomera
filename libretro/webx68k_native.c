/* WebX68k（emscripten）以外でのビルド時に使う、WebX68k の core-shim.c（JS 側）が定義する関数のスタブ。
 * 戻り値は WebX68k 側 core-shim.c の既定値（JS 側で何も設定していない時の値）に合わせる。
 * SCSI・HostFS・デバッグ用フックは WebX68k の機能なので、ここでは使えない（FD と SASI は使える）。 */
/* Copyright (C) 2026 yasoteien
 * SPDX-License-Identifier: GPL-2.0-only */
void webx68k_boot_pc_trace_watch_refresh(void) {}
void webx68k_code_entry_watch_refresh(void) {}
void webx68k_drv_hook_refresh(void) {}
int webx68k_hostfs_request(unsigned int addr) { return 0; }  /* 既定の動作（フォールバック） */
void webx68k_iocs_f5_watch_refresh(void) {}
void webx68k_leave_rom_watch_refresh(void) {}
void webx68k_mem_read_watch_refresh(void) {}
void webx68k_ram_locate_watch_refresh(void) {}
void webx68k_ram_watch_refresh(void) {}
void webx68k_rom_entry_trace_watch_refresh(void) {}
int webx68k_scsi_bus_log_max(void) { return 4000; }  /* 既定値 */
int webx68k_scsi_bus_pc_limit(void) { return 32; }  /* 既定値 */
int webx68k_scsi_cmd_answer_cmd(void) { return -1; }  /* 既定値 */
int webx68k_scsi_cmd_answer_off(void) { return -1; }  /* 既定値 */
int webx68k_scsi_cmd_answer_val(void) { return 0; }  /* 既定値 */
int webx68k_scsi_cmd_fill_cmd(void) { return -1; }  /* 既定値 */
int webx68k_scsi_cmd_fill_hi(void) { return -1; }  /* 既定値 */
int webx68k_scsi_cmd_fill_lo(void) { return -1; }  /* 既定値 */
int webx68k_scsi_cmd_fill_val(void) { return 0; }  /* 既定値 */
int webx68k_scsi_drv_attr(void) { return 0x4000; }  /* 既定値 */
unsigned int webx68k_scsi_drv_next(void) { return -1; }  /* 既定値 */
unsigned int webx68k_scsi_drv_ram(void) { return 0; }  /* 既定値 */
unsigned int webx68k_scsi_drv_ram_from(void) { return 0x66ca; }  /* 既定値 */
int webx68k_scsi_get_size(void) { return -1; }  /* フォールバック（通常処理へ進む値） */
int webx68k_scsi_init_a4(void) { return 0x00ea0100; }  /* 既定値 */
int webx68k_scsi_init_d2(void) { return 1; }  /* 既定値 */
int webx68k_scsi_oracle_reply(void) { return 1; }  /* 既定値 */
int webx68k_scsi_read_sector(unsigned int lba, unsigned char *buf) { return -1; }  /* フォールバック（通常処理へ進む値） */
int webx68k_scsi_reply_bpb(void) { return 0x00ea0600; }  /* 既定値 */
int webx68k_scsi_reply_d0(void) { return -1; }  /* 既定値 */
int webx68k_scsi_reply_end(void) { return 0x00ea0500; }  /* 既定値 */
int webx68k_scsi_reply_err(void) { return 0; }  /* 既定値 */
int webx68k_scsi_reply_init_once(void) { return 1; }  /* 既定値 */
int webx68k_scsi_reply_status(void) { return -1; }  /* 既定値 */
int webx68k_scsi_reply_units(void) { return 1; }  /* 既定値 */
int webx68k_scsi_req_status_off(void) { return -1; }  /* 既定値 */
int webx68k_scsi_req_status_val(void) { return 0; }  /* 既定値 */
int webx68k_scsi_rom_byte(int i) { return -1; }  /* フォールバック（通常処理へ進む値） */
unsigned int webx68k_scsi_rom_header_end(void) { return 0; }  /* 既定値 */
int webx68k_scsi_rom_len(void) { return 0; }  /* フォールバック（通常処理へ進む値） */
int webx68k_scsi_spc_cdb_from_temp(void) { return 1; }  /* 既定値 */
int webx68k_scsi_spc_clear_on_pctl(void) { return 1; }  /* 既定値 */
int webx68k_scsi_spc_ints_disc(void) { return 0x04; }  /* 既定値 */
int webx68k_scsi_spc_ints_sel(void) { return 0x08; }  /* 既定値 */
int webx68k_scsi_spc_ints_timeout(void) { return 0x20; }  /* 既定値 */
int webx68k_scsi_spc_ints_xfer(void) { return 0x10; }  /* 既定値 */
int webx68k_scsi_spc_phase_bits(void) { return -1; }  /* 既定値 */
int webx68k_scsi_spc_psns(void) { return -1; }  /* 既定値 */
int webx68k_scsi_spc_psns_a(void) { return 0x8a; }  /* 既定値 */
int webx68k_scsi_spc_psns_b(void) { return 0x0a; }  /* 既定値 */
int webx68k_scsi_spc_psns_base(void) { return 0; }  /* 既定値 */
int webx68k_scsi_spc_ssts(void) { return -1; }  /* 既定値 */
int webx68k_scsi_spc_ssts_base(void) { return 0; }  /* 既定値 */
int webx68k_scsi_spc_ssts_data_bit(void) { return 0x20; }  /* 既定値 */
int webx68k_scsi_spc_ssts_tc0_bit(void) { return 0x10; }  /* 既定値 */
int webx68k_scsi_spc_target(void) { return -1; }  /* 既定値 */
int webx68k_scsi_sram_boot_addr(void) { return 0; }  /* 既定値 */
int webx68k_scsi_sram_init(void) { return 0; }  /* フォールバック（通常処理へ進む値） */
int webx68k_scsi_verbose_log(void) { return 0; }  /* 既定値 */
int webx68k_scsi_write_sector(unsigned int lba, const unsigned char *buf) { return -1; }  /* フォールバック（通常処理へ進む値） */
int webx68k_sram_corrupt_offset(void) { return -1; }  /* 既定値 */
int webx68k_sram_corrupt_value(void) { return 0; }  /* 既定値 */
