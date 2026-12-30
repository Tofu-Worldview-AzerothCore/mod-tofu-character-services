-- revert_tofu_character_services_2026_12_29_00_talent_builds.sql
-- Drops tofu_talent_equipped (only the names of builds taken from other characters are lost). set_id stays INT, which the module's older versions read just as well. Run by hand against acore_characters only after the module is back at a version without the table, because a missing table stops the worldserver.
-- Schema: acore_characters. Re-runnable. No stock rows or tables change.
-- Check: SHOW TABLES FROM acore_characters LIKE 'tofu_talent_equipped';  -- expected no rows

DROP TABLE IF EXISTS `tofu_talent_equipped`;
