#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include "agent.h"
#include "http.h"

#define CONFIG_PATH "/etc/abls/abls-agent-test@UUID_TEST.conf"
#define EXISTING_UUID "11111111-1111-4111-8111-111111111111"

static const gchar *test_path ( const gchar *path )
{
  return g_strcmp0 ( path, CONFIG_PATH ) == 0 ? g_getenv ( "TEST_CONFIG_PATH" ) : path;
}

JsonNode *Json_read_from_file ( gchar *filename )
{
  JsonNode *(*real_read)(gchar *) = dlsym ( RTLD_NEXT, "Json_read_from_file" );
  return real_read ( (gchar *)test_path ( filename ) );
}

gboolean g_file_test ( const gchar *filename, GFileTest test )
{
  gboolean (*real_test)(const gchar *, GFileTest) = dlsym ( RTLD_NEXT, "g_file_test" );
  return real_test ( test_path ( filename ), test );
}

gboolean Json_write_to_file ( gchar *filename, JsonNode *node )
{
  gboolean (*real_write)(gchar *, JsonNode *) = dlsym ( RTLD_NEXT, "Json_write_to_file" );
  if (g_getenv ( "TEST_WRITE_FAILURE" )) return FALSE;
  return real_write ( (gchar *)test_path ( filename ), node );
}

int chmod ( const char *path, mode_t mode )
{
  return syscall ( SYS_fchmodat, AT_FDCWD, test_path ( path ), mode );
}

int chown ( const char *path, uid_t owner, gid_t group )
{
  if (g_strcmp0 ( path, CONFIG_PATH ) == 0 && g_getenv ( "TEST_CHOWN_FAILURE" ))
    { errno = EPERM; return -1; }
  return syscall ( SYS_fchownat, AT_FDCWD, test_path ( path ), owner, group, 0 );
}

struct group *getgrnam ( const char *name )
{
  if (g_strcmp0 ( name, "abls" ) == 0) return getgrgid ( getegid() );
  struct group *(*real_getgrnam)(const char *) = dlsym ( RTLD_NEXT, "getgrnam" );
  return real_getgrnam ( name );
}

uid_t getuid ( void )
{
  return g_getenv ( "TEST_ROOT" ) ? 0 : geteuid();
}

JsonNode *Http_Post_to_global_API ( struct ABLS_AGENT *agent, gchar *uri, JsonNode *payload )
{
  (void)agent;
  (void)uri;
  (void)payload;
  g_print ( "API_REACHED\n" );
  JsonNode *response = Json_create();
  Json_add_int ( response, "http_code", 200 );
  Json_add_int ( response, "log_level", 6 );
  Json_add_bool ( response, "enable", FALSE );
  return response;
}

static void run_agent ( const gchar *option )
{
  gchar **names = g_listenv();
  for (gchar **name = names; *name; name++)
    if (g_str_has_prefix ( *name, "ABLS_" )) g_unsetenv ( *name );
  g_strfreev ( names );
  g_setenv ( "ABLS_CONFIG_FILE", "/nonexistent/agent-config-test.json", TRUE );
  g_setenv ( "ABLS_STANDALONE", "FALSE", TRUE );
  if (g_strcmp0 ( option, "standalone" ) == 0) g_setenv ( "ABLS_MASTER_HOSTNAME", "localhost", TRUE );

  gchar *argv[] = {
    "agent-config-test", "--agent-tech-id", "UUID_TEST", "--api-url", "example.invalid",
    "--domain-uuid", "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
    "--domain-secret", "test-secret", NULL, NULL, NULL
  };
  gint argc = 9;
  if (g_strcmp0 ( option, "save" ) == 0) argv[argc++] = "--save";
  if (g_strcmp0 ( option, "standalone" ) == 0)
    { argv[argc++] = "--standalone"; argv[argc++] = "--save"; }
  if (g_strcmp0 ( option, "existing" ) == 0)
    { argv[argc++] = "--server-uuid"; argv[argc++] = EXISTING_UUID; }
  Agent_init ( argv[0], "test", "test", 0, argc, argv );
  g_assert_not_reached();
}

static gchar *setup_config ( void )
{
  GError *error = NULL;
  gchar *dir = g_dir_make_tmp ( "agent-config-test-XXXXXX", &error );
  g_assert_no_error ( error );
  gchar *path = g_build_filename ( dir, "agent.json", NULL );
  g_setenv ( "TEST_CONFIG_PATH", path, TRUE );
  g_free ( dir );
  return path;
}

static void cleanup_config ( gchar *path )
{
  gchar *dir = g_path_get_dirname ( path );
  if (g_file_test ( path, G_FILE_TEST_EXISTS )) g_assert_cmpint ( g_unlink ( path ), ==, 0 );
  g_assert_cmpint ( g_rmdir ( dir ), ==, 0 );
  g_free ( dir );
  g_free ( path );
}

static void test_auto_save ( void )
{
  if (g_test_subprocess()) { run_agent ( NULL ); return; }
  gchar *path = setup_config();
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_passed();
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  JsonNode *saved = Json_read_from_file ( path );
  g_assert_nonnull ( saved );
  gchar *uuid = g_strdup ( Json_get_string ( saved, "server_uuid" ) );
  g_assert_true ( UUID_is_valid ( uuid ) );
  g_assert_false ( Json_has_member ( saved, "save" ) );
  Json_unref ( saved );
  struct stat st;
  g_assert_cmpint ( stat ( path, &st ), ==, 0 );
  g_assert_cmpint ( st.st_mode & 0777, ==, 0640 );
  g_assert_cmpint ( st.st_gid, ==, getegid() );

  g_unsetenv ( "TEST_ROOT" );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_passed();
  g_test_trap_assert_stdout ( "*API_REACHED*" );
  saved = Json_read_from_file ( path );
  g_assert_cmpstr ( Json_get_string ( saved, "server_uuid" ), ==, uuid );
  Json_unref ( saved );
  g_free ( uuid );
  cleanup_config ( path );
}

static void test_save_failure ( void )
{
  if (g_test_subprocess()) { run_agent ( NULL ); return; }
  gchar *path = setup_config();
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_setenv ( "TEST_WRITE_FAILURE", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_failed();
  g_test_trap_assert_stdout ( "*Unable to save local config*" );
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  g_unsetenv ( "TEST_WRITE_FAILURE" );
  g_unsetenv ( "TEST_ROOT" );
  cleanup_config ( path );
}

static void test_existing_config ( void )
{
  if (g_test_subprocess()) { run_agent ( NULL ); return; }
  gchar *path = setup_config();
  g_assert_true ( g_file_set_contents ( path, "{\"description\":\"preserved\"}", -1, NULL ) );
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_passed();
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  JsonNode *saved = Json_read_from_file ( path );
  g_assert_nonnull ( saved );
  g_assert_cmpstr ( Json_get_string ( saved, "description" ), ==, "preserved" );
  g_assert_true ( UUID_is_valid ( Json_get_string ( saved, "server_uuid" ) ) );
  Json_unref ( saved );
  g_unsetenv ( "TEST_ROOT" );
  cleanup_config ( path );
}

static void test_group_failure ( void )
{
  if (g_test_subprocess()) { run_agent ( NULL ); return; }
  gchar *path = setup_config();
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_setenv ( "TEST_CHOWN_FAILURE", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_failed();
  g_test_trap_assert_stdout ( "*Unable to set group abls*" );
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  g_unsetenv ( "TEST_CHOWN_FAILURE" );
  g_unsetenv ( "TEST_ROOT" );
  cleanup_config ( path );
}

static void test_existing_uuid ( void )
{
  if (g_test_subprocess()) { run_agent ( "existing" ); return; }
  gchar *path = setup_config();
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_passed();
  g_test_trap_assert_stdout ( "*API_REACHED*" );
  g_assert_false ( g_file_test ( path, G_FILE_TEST_EXISTS ) );
  cleanup_config ( path );
}

static void test_explicit_save ( void )
{
  if (g_test_subprocess()) { run_agent ( "save" ); return; }
  gchar *path = setup_config();
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_passed();
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  JsonNode *saved = Json_read_from_file ( path );
  g_assert_nonnull ( saved );
  g_assert_true ( UUID_is_valid ( Json_get_string ( saved, "server_uuid" ) ) );
  g_assert_false ( Json_has_member ( saved, "save" ) );
  Json_unref ( saved );
  g_unsetenv ( "TEST_ROOT" );
  cleanup_config ( path );
}

static void test_invalid_config ( void )
{
  if (g_test_subprocess()) { run_agent ( NULL ); return; }
  gchar *path = setup_config();
  g_assert_true ( g_file_set_contents ( path, "{invalid", -1, NULL ) );
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_failed();
  g_test_trap_assert_stdout ( "*Unable to read existing local config*" );
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  gchar *content = NULL;
  g_assert_true ( g_file_get_contents ( path, &content, NULL, NULL ) );
  g_assert_cmpstr ( content, ==, "{invalid" );
  g_free ( content );
  g_unsetenv ( "TEST_ROOT" );
  cleanup_config ( path );
}

static void test_auto_save_requires_root ( void )
{
  if (g_test_subprocess()) { run_agent ( NULL ); return; }
  if (geteuid() == 0) { g_test_skip ( "Test requires an unprivileged user" ); return; }
  gchar *path = setup_config();
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_failed();
  g_test_trap_assert_stdout ( "*Must be root to save config*" );
  g_test_trap_assert_stdout_unmatched ( "*API_REACHED*" );
  g_assert_false ( g_file_test ( path, G_FILE_TEST_EXISTS ) );
  cleanup_config ( path );
}

static void test_standalone ( void )
{
  if (g_test_subprocess()) { run_agent ( "standalone" ); return; }
  gchar *path = setup_config();
  g_setenv ( "TEST_ROOT", "1", TRUE );
  g_test_trap_subprocess ( NULL, 10 * G_USEC_PER_SEC, 0 );
  g_test_trap_assert_passed();
  JsonNode *saved = Json_read_from_file ( path );
  g_assert_nonnull ( saved );
  g_assert_false ( Json_has_member ( saved, "server_uuid" ) );
  Json_unref ( saved );
  g_unsetenv ( "TEST_ROOT" );
  cleanup_config ( path );
}

int main ( int argc, char **argv )
{
  g_test_init ( &argc, &argv, NULL );
  g_test_add_func ( "/agent-config/auto-save", test_auto_save );
  g_test_add_func ( "/agent-config/auto-save-requires-root", test_auto_save_requires_root );
  g_test_add_func ( "/agent-config/save-failure", test_save_failure );
  g_test_add_func ( "/agent-config/existing-config", test_existing_config );
  g_test_add_func ( "/agent-config/group-failure", test_group_failure );
  g_test_add_func ( "/agent-config/existing-uuid", test_existing_uuid );
  g_test_add_func ( "/agent-config/explicit-save", test_explicit_save );
  g_test_add_func ( "/agent-config/invalid-config", test_invalid_config );
  g_test_add_func ( "/agent-config/standalone", test_standalone );
  return g_test_run();
}
