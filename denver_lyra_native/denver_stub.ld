SECTIONS
{
  . = 0x0207de88;
  .text : { *(.text) }
  .bss : { *(.bss) }
}

denver_app_switch = 0x02017444;
denver_game4_epilogue = 0x0201cb78;
denver_malloc = 0x0204afb4;
denver_game4_resume = 0x0201ca9c;
denver_spi_read = 0x02049880;
denver_dcache_sync = 0x02039bd4;
denver_icache_sync = 0x02039b58;
denver_free = 0x0204b098;
denver_stock_post_game = 0x0201f1a4;
game_background = 0x0209e0b0;
denver_game_display_cleanup = 0x0201f094;
denver_tick_counter = 0x0209e720;
denver_input_dispatch = 0x02006948;
denver_input_done = 0x02006a78;
denver_stock_clear_bg = 0x0200c5a8;
