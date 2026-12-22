/* Host unit test for src/rig_rv.c: reference build, multi-build RVA table, named params, rig_rv_has, reset. */
#include "../rig.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void rig_log(const char *fmt, ...) { (void)fmt; }

int main(void) {
    unsetenv("DSRIG_RV_TABLE");
    /* 1. Reference build (25846389): no table loaded, identity mapping */
    assert(rig_rv_load(RIG_BUILD, NULL) == 0);
    assert(rig_rv_on == 0);
    assert(strcmp(rig_game_build(), RIG_BUILD) == 0);
    assert(strcmp(rig_rv_ranges_name(), "det_ranges.tsv") == 0);
    assert(rig_rv_has(0xD1B648) == 1);
    assert(rv(0xD1B648) == 0xD1B648);

    /* 2. Non-reference build without table -> refused */
    assert(rig_rv_load("26999999", "/nonexistent_dir_rv_test") != 0);
    assert(rig_rv_on == 0);

    /* 3. Non-reference build with table + named params */
    char dir[] = "/tmp/rig_rv_test.XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char rvad[256], tsv[320];
    snprintf(rvad, sizeof rvad, "%s/rva", dir);
    assert(mkdir(rvad, 0755) == 0);
    snprintf(tsv, sizeof tsv, "%s/26999999_mac.tsv", rvad);
    FILE *f = fopen(tsv, "w");
    assert(f != NULL);
    fputs("# sample multi-build table\n"
          "ga_uuid\t11111111-2222-3333-4444-555555555555\n"
          "image_end\t0x6E10000\n"
          "cave_lo\t0x6100000\n"
          "cave_hi\t0x6100800\n"
          "slot_lo\t0x6C00000\n"
          "slot_hi\t0x6C00800\n"
          "prologue_0xF3D8B8\t0xA9BB5FF8\n"
          "0xD1B648\t0xD2B648\tmethod\tMainFlow.Update\tmoved\n"
          "0xF3D8B8\t0xF4D8B8\tmethod\tTooltip_ETC.Show\tmoved\n"
          "# GONE 0x123456 method Removed\n", f);
    fclose(f);

    assert(rig_rv_load("26999999", dir) == 0);
    assert(rig_rv_on == 1);
    assert(strcmp(rig_game_build(), "26999999") == 0);
    assert(strcmp(rig_rv_ranges_name(), "det_ranges_26999999.tsv") == 0);
    assert(rig_rv_has(0xD1B648) == 1);
    assert(rv(0xD1B648) == 0xD2B648);
    assert(rig_rv_has(0xF3D8B8) == 1);
    assert(rv(0xF3D8B8) == 0xF4D8B8);
    assert(rig_rv_has(0x123456) == 0);
    assert(rig_rv_missing_count() == 0);   /* rig_rv_has does not count as a missing lookup */
    assert(rv(0x123456) == 0x123456);
    assert(rig_rv_missing_count() == 1);

    uint64_t v = 0;
    assert(rig_rv_param("image_end", &v) && v == 0x6E10000ULL);
    assert(rig_rv_param("IMAGE_END", &v) && v == 0x6E10000ULL);
    assert(rig_rv_param("cave_lo", &v) && v == 0x6100000ULL);
    assert(rig_rv_param("cave_hi", &v) && v == 0x6100800ULL);
    assert(rig_rv_param("slot_lo", &v) && v == 0x6C00000ULL);
    assert(rig_rv_param("slot_hi", &v) && v == 0x6C00800ULL);
    assert(rig_rv_param("prologue_0xf3d8b8", &v) && v == 0xA9BB5FF8ULL);
    assert(rig_rv_param("ga_uuid", &v) == 0);
    const char *u = rig_rv_str_param("ga_uuid");
    assert(u && strcmp(u, "11111111-2222-3333-4444-555555555555") == 0);
    assert(rig_rv_param("nonexistent", &v) == 0);

    /* 4. Duplicate reference address -> rejected */
    snprintf(tsv, sizeof tsv, "%s/26999998_mac.tsv", rvad);
    f = fopen(tsv, "w");
    assert(f != NULL);
    fputs("0xD1B648\t0xD2B648\n0xD1B648\t0xD3B648\n", f);
    fclose(f);
    assert(rig_rv_load("26999998", dir) != 0);

    /* 5. Real Update 4 Beta table (27316807) loads cleanly with all named params & resolved RVAs */
    assert(rig_rv_load("27316807", "../..") == 0);
    assert(rig_rv_on == 1);
    assert(rig_is_ref_build() == 0);
    assert(strcmp(rig_game_build(), "27316807") == 0);
    assert(strcmp(rig_rv_ranges_name(), "det_ranges_27316807.tsv") == 0);
    u = rig_rv_str_param("ga_uuid");
    assert(u && strcmp(u, "C717376C-518E-3DBA-9405-3560978CC671") == 0);
    assert(rig_rv_param("image_end", &v) && v == 0x7048000ULL);
    assert(rig_rv_param("steam_gate", &v) && v == 0xE1F4E8ULL);
    assert(rig_rv_param("gameover_pred_inverted", &v) == 0);
    assert(rig_rv_has(0x814890) && rv(0x814890) == 0x856450);   /* CampaignSaveLoader.Save */
    assert(rig_rv_has(0xC0678C) && rv(0xC0678C) == 0xCE0138);   /* InteractionRunner.Run */
    assert(rig_rv_has(0xDCA568) && rv(0xDCA568) == 0xEEC0C4);   /* TaskFinishEventHandler.ProduceCraft */
    assert(rig_rv_has(0xF70150) && rv(0xF70150) == 0x10CEE50);  /* SubUI_SaveFileButton.SetData */
    assert(rig_rv_missing_count() == 0);

    /* 6. Real Update 4 Beta 0.4.41 table (27498443) loads cleanly with all named params & resolved RVAs */
    assert(rig_rv_load("27498443", "../..") == 0);
    assert(rig_rv_on == 1);
    assert(rig_is_ref_build() == 0);
    assert(strcmp(rig_game_build(), "27498443") == 0);
    assert(strcmp(rig_rv_ranges_name(), "det_ranges_27498443.tsv") == 0);
    u = rig_rv_str_param("ga_uuid");
    assert(u && strcmp(u, "73FC0E1E-1523-302E-B031-8DB5DF7695A4") == 0);
    assert(rig_rv_param("image_end", &v) && v == 0x7030000ULL);
    assert(rig_rv_param("steam_gate", &v) && v == 0xE215A0ULL);
    assert(rig_rv_param("gameover_pred_inverted", &v) && v == 1ULL);
    assert(rig_rv_has(0x814890) && rv(0x814890) == 0x854380);   /* CampaignSaveLoader.Save */
    assert(rig_rv_has(0xC0678C) && rv(0xC0678C) == 0xCE5B1C);   /* InteractionRunner.Run */
    assert(rig_rv_has(0xD8DA20) && rv(0xD8DA20) == 0xEAF474);   /* EntityEventHandler.<>c.<CheckGameOver>b__73_0 */
    assert(rig_rv_has(0xDCA568) && rv(0xDCA568) == 0xEEE864);   /* TaskFinishEventHandler.ProduceCraft */
    assert(rig_rv_has(0xF70150) && rv(0xF70150) == 0x10D209C);  /* SubUI_SaveFileButton.SetData */
    assert(rig_rv_missing_count() == 0);

    /* 7. Real Update 4 0.4.42 table (27594528) loads cleanly with all named params & resolved RVAs */
    assert(rig_rv_load("27594528", "../..") == 0);
    assert(rig_rv_on == 1);
    assert(rig_is_ref_build() == 0);
    assert(strcmp(rig_game_build(), "27594528") == 0);
    assert(strcmp(rig_rv_ranges_name(), "det_ranges_27594528.tsv") == 0);
    u = rig_rv_str_param("ga_uuid");
    assert(u && strcmp(u, "7E9F35FE-88DA-3F24-8F5F-D518638DAD7C") == 0);
    assert(rig_rv_param("image_end", &v) && v == 0x7034000ULL);
    assert(rig_rv_param("steam_gate", &v) && v == 0xE23FE0ULL);
    assert(rig_rv_param("gameover_pred_inverted", &v) && v == 1ULL);
    assert(rig_rv_has(0x814890) && rv(0x814890) == 0x854778);   /* CampaignSaveLoader.Save */
    assert(rig_rv_has(0xC0678C) && rv(0xC0678C) == 0xCE7D4C);   /* InteractionRunner.Run */
    assert(rig_rv_has(0xD74C08) && rv(0xD74C08) == 0xE97758);   /* CampaignLoadingEventHandler.<OnEvent>d__108.MoveNext */
    assert(rig_rv_has(0xD7709C) && rv(0xD7709C) == 0xE9ABCC);   /* CampaignLoadingEventHandler.<WaitForDefaultTicks>d__110.MoveNext */
    assert(rig_rv_has(0xD772A0) && rv(0xD772A0) == 0xE9ADD0);   /* CampaignLoadingEventHandler.<WaitUntilGameStabilizes>d__111.MoveNext */
    assert(rig_rv_has(0xD8DA20) && rv(0xD8DA20) == 0xEB24F0);   /* EntityEventHandler.<>c.<CheckGameOver>b__73_0 */
    assert(rig_rv_has(0xDCA568) && rv(0xDCA568) == 0xEF18D8);   /* TaskFinishEventHandler.ProduceCraft */
    assert(rig_rv_has(0xF70150) && rv(0xF70150) == 0x10D5110);  /* SubUI_SaveFileButton.SetData */
    assert(rig_rv_has(0xFCB300) && rv(0xFCB300) == 0x11130CC);  /* CampaignSaveHelper.SaveAutoSaveFile */
    assert(rig_rv_has(0xFCCE18) && rv(0xFCCE18) == 0x11150D4);  /* CampaignSaveHelper.<ProcessPendingAutoSave>d__59.MoveNext */
    assert(rig_rv_has(0xFCD068) && rv(0xFCD068) == 0x11153A4);  /* CampaignSaveHelper.<StartAutoSave>d__62.MoveNext */
    assert(rig_rv_missing_count() == 0);

    /* 8. Back to reference build clears rig_rv_on and game_build */
    assert(rig_rv_load(RIG_BUILD, NULL) == 0);
    assert(rig_rv_on == 0);
    assert(rig_is_ref_build() == 1);
    assert(strcmp(rig_game_build(), RIG_BUILD) == 0);
    assert(strcmp(rig_rv_ranges_name(), "det_ranges.tsv") == 0);
    assert(rig_rv_param("image_end", &v) == 0);
    assert(rig_rv_param("gameover_pred_inverted", &v) == 0);

    puts("PASS rig_rv_test: reference, multi-build table, named params, rig_rv_has, duplicate reject, 27316807/27498443/27594528 tables, reset");
    return 0;
}
