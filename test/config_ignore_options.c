#include "options/m_config_frontend.h"
#include "test_utils.h"

struct test_opts {
    char **ignore_options;
    int font_size;
    int volume;
    int audio_id;
    struct m_rel_time start;
    struct m_rel_time end;
    char **headers;
    char **demuxer_options;
};

#define OPT_BASE_STRUCT struct test_opts
static const struct m_sub_options test_opts = {
    .opts = (const struct m_option[]){
        {"config-ignore-options", OPT_STRINGLIST(ignore_options), .flags = M_OPT_NOCFG},
        {"sub-font-size", OPT_INT(font_size)},
        {"sub-size", OPT_ALIAS("sub-font-size")},
        {"volume", OPT_INT(volume)},
        {"aid", OPT_INT(audio_id)},
        {"start", OPT_REL_TIME(start)},
        {"end", OPT_REL_TIME(end)},
        {"http-header-fields", OPT_STRINGLIST(headers)},
        {"demuxer-lavf-o", OPT_KEYVALUELIST(demuxer_options)},
        {0},
    },
    .size = sizeof(struct test_opts),
    .defaults = &(const struct test_opts){.font_size = 38, .volume = 100},
};

static void test_prefetch_snapshot(void)
{
    struct m_config *config = m_config_new(NULL, mp_null_log, &test_opts);
    bstr headers = bstr0("http-header-fields");
    bstr lavf_append = bstr0("demuxer-lavf-o-add");
    bstr audio = bstr0("aid");
    assert_int_equal(m_config_set_option_cli(config, audio, bstr0("1"), 0), 0);
    assert_int_equal(m_config_set_option_cli(config, headers, bstr0("X-Episode: current"),
                                             M_SETOPT_BACKUP), 0);
    struct m_config *snapshot = m_config_new_file_snapshot(config, config, &test_opts);
    struct test_opts *opts = config->optstruct;
    struct test_opts *next = snapshot->optstruct;
    assert_string_equal(opts->headers[0], "X-Episode: current");
    assert_int_equal(next->headers == NULL, true);
    assert_int_equal(m_config_set_option_cli(snapshot, headers, bstr0("X-Episode: next"),
                                             M_SETOPT_SNAPSHOT), 0);
    assert_int_equal(m_config_set_option_cli(snapshot, lavf_append, bstr0("http_persistent=0"),
                                             M_SETOPT_SNAPSHOT), 0);
    assert_int_equal(m_config_file_snapshot_matches(snapshot, config), false);

    m_config_restore_backups(config);
    assert_int_equal(m_config_set_option_cli(config, headers, bstr0("X-Episode: next"), 0), 0);
    assert_int_equal(m_config_set_option_cli(config, lavf_append, bstr0("http_persistent=0"), 0), 0);
    assert_int_equal(m_config_set_option_cli(config, audio, bstr0("0"), 0), 0);
    assert_int_equal(m_config_set_option_cli(config, bstr0("start"), bstr0("3"), 0), 0);
    assert_int_equal(m_config_set_option_cli(config, bstr0("end"), bstr0("8"), 0), 0);
    assert_int_equal(m_config_file_snapshot_matches(snapshot, config), true);
    assert_int_equal(m_config_set_option_cli(config, headers, bstr0("X-Episode: other"), 0), 0);
    assert_int_equal(m_config_file_snapshot_matches(snapshot, config), false);
    assert_string_equal(next->headers[0], "X-Episode: next");
    talloc_free(config);
}

int main(void)
{
    struct m_config *config = m_config_new(NULL, mp_null_log, &test_opts);
    struct test_opts *opts = config->optstruct;
    bstr guard = bstr0("config-ignore-options");
    bstr font_size = bstr0("sub-font-size"), volume = bstr0("volume");

    assert_int_equal(m_config_set_option_cli(config, guard, font_size,
                                            M_SETOPT_FROM_CMDLINE), 0);
    assert_int_equal(m_config_set_option_cli(config, font_size, bstr0("112"),
                                            M_SETOPT_FROM_CONFIG_FILE), 0);
    assert_int_equal(m_config_set_option_cli(config, volume, bstr0("61"),
                                            M_SETOPT_FROM_CONFIG_FILE), 0);
    assert_int_equal(opts->font_size, 38);
    assert_int_equal(opts->volume, 61);

    struct m_profile *profile = m_config_add_profile(config, "test");
    assert_int_equal(m_config_set_profile_option(config, profile, bstr0("sub-size"),
                                                 bstr0("96")), 0);
    assert_int_equal(m_config_set_profile_option(config, profile, volume, bstr0("73")), 1);
    assert_int_equal(m_config_set_profile(config, "test", 0), 0);
    assert_int_equal(opts->font_size, 38);
    assert_int_equal(opts->volume, 73);

    assert_int_equal(m_config_set_option_cli(config, font_size, bstr0("40"),
                                            M_SETOPT_FROM_CMDLINE), 0);
    assert_int_equal(opts->font_size, 40);
    talloc_free(config);
    test_prefetch_snapshot();
    return 0;
}
