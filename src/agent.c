/******************************************************************************************************************************/
/* ABLS-AGENT-LIBS/agent.c     Gestion de la couche commune à tous les agents                                                 */
/* Projet Abls-Habitat                               Gestion d'habitat                                                        */
/* Auteur: LEFEVRE Sebastien                                                                                                  */
/******************************************************************************************************************************/
/*
 * agent.c
 * This file is part of Abls-Habitat
 *
 * Copyright (C) 1988-2026 - Sébastien LEFÈVRE
 *
 * ABLS-AGENT-LIBS is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * ABLS-AGENT-LIBS is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with ABLS-AGENT-LIBS; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor,
 * Boston, MA  02110-1301  USA
 */

 #define _GNU_SOURCE
 #include <sys/stat.h>
 #include <sys/prctl.h>
 #include <unistd.h>
 #include <stdlib.h>
 #include <locale.h>
 #include <stdarg.h>
 #include <grp.h>
 #include <pwd.h>

/**************************************************** Prototypes de fonctions *************************************************/
 #include "agent_private.h"

/******************************************************************************************************************************/
/* Agent_send_comm_to_master: Envoi le statut de la comm au master                                                            */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: aucune                                                                                                             */
/******************************************************************************************************************************/
 void Agent_send_comm_to_master ( struct ABLS_AGENT *agent, gboolean etat )
  { if (!agent) return;

    if (agent->comm_status != etat || agent->comm_next_update <= time(NULL))
     { Mqtt_Send_WATCHDOG ( agent, "IO_COMM", (etat ? 900 : 0) );
       agent->comm_status = etat;
       agent->comm_next_update = time(NULL) + 60;                                                       /* Toutes les minutes */
     }
  }
/******************************************************************************************************************************/
/* Agent_status_publish: Publie vers l'API l'état de vie de l'agent, et le status en haut de la pile si demandé               */
/* Entrée: La structure afférente, TRUE pour joindre le status (message retenu), et l'état de vie                             */
/* Sortie: aucune                                                                                                             */
/******************************************************************************************************************************/
 static void Agent_status_publish ( struct ABLS_AGENT *agent, gboolean with_status, gboolean alive )
  { if (!agent || !agent->mqtt_api) return;

    gchar *status = NULL;
    if (with_status)
     { g_rw_lock_reader_lock ( &agent->status_stack_lock );
       status = g_strdup ( agent->status_stack ? agent->status_stack->data : "" );
       g_rw_lock_reader_unlock ( &agent->status_stack_lock );                      /* Jamais d'envoi MQTT en tenant le verrou */
       if (!status) return;
       Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_NOTICE, "%s (alive=%s)", status, (alive ? "true" : "false") );
     }

    if (Mqtt_is_connected ( agent->mqtt_api ))                         /* Sinon, le front de reconnexion republiera le status */
     { JsonNode *RootNode = Json_create();
       if (RootNode)
        { if (status) Json_add_string ( RootNode, "status", status );
          Json_add_bool ( RootNode, "alive", alive );
          Json_add_bool ( RootNode, "mqtt_local_connected", Mqtt_is_connected ( agent->mqtt_local ) );
          Agent_send_mqtt_api_message ( agent, RootNode, with_status,   /* Un signe de vie seul n'écrase pas le status retenu */
                                        "AGENT/%s/STATUS", agent->agent_tech_id );
          Json_unref ( RootNode );
        }
     }
    g_free ( status );
  }
/******************************************************************************************************************************/
/* Agent_status_stack_push: Empile un status texte de l'agent, sans le publier                                                */
/* Entrée: La structure afférente et le status, dont la pile prend possession                                                 */
/* Sortie: un identifiant de push, à fournir à Agent_status_pop                                                               */
/******************************************************************************************************************************/
 static gpointer Agent_status_stack_push ( struct ABLS_AGENT *agent, gchar *status )
  { if (!agent || !status) return(NULL);

    g_rw_lock_writer_lock ( &agent->status_stack_lock );
    agent->status_stack = g_slist_prepend ( agent->status_stack, status );
    g_rw_lock_writer_unlock ( &agent->status_stack_lock );
    return(status);
  }
/******************************************************************************************************************************/
/* Agent_status_push: Empile un status texte de l'agent et le publie vers l'API                                               */
/* Entrée: La structure afférente et une chaine formatée variadique                                                           */
/* Sortie: un identifiant de push, à fournir à Agent_status_pop                                                               */
/******************************************************************************************************************************/
 gpointer Agent_status_push ( struct ABLS_AGENT *agent, gchar *format, ... )
  { va_list ap;

    if (!agent || !format) return(NULL);

    va_start ( ap, format );
    gchar *status = g_strdup_vprintf ( format, ap );
    va_end ( ap );

    if (!Agent_status_stack_push ( agent, status )) return(NULL);
    Agent_status_publish ( agent, TRUE, TRUE );
    return(status);
  }
/******************************************************************************************************************************/
/* Agent_status_pop: Dépile le status identifié par handle                                                                    */
/* Entrée: La structure afférente et l'identifiant renvoyé par Agent_status_push                                              */
/* Sortie: aucune. Le status suivant n'est republié que si le handle était en haut de la pile                                 */
/******************************************************************************************************************************/
 void Agent_status_pop ( struct ABLS_AGENT *agent, gpointer handle )
  { if (!agent || !handle) return;

    g_rw_lock_writer_lock ( &agent->status_stack_lock );
    if (!g_slist_find ( agent->status_stack, handle ))
     { g_rw_lock_writer_unlock ( &agent->status_stack_lock );
       Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_WARNING, "Unknown status handle, dropping" );
       return;
     }
    gboolean was_top = (agent->status_stack->data == handle);
    agent->status_stack = g_slist_remove ( agent->status_stack, handle );
    g_rw_lock_writer_unlock ( &agent->status_stack_lock );

    g_free ( handle );
    if (was_top) Agent_status_publish ( agent, TRUE, TRUE );
  }
/******************************************************************************************************************************/
/* Agent_get_memory_usage: Lit l'usage mémoire du processus dans procfs                                                       */
/* Entrée: pointeurs de sortie pour la mémoire virtuelle et la RSS, en kB                                                     */
/* Sortie: TRUE si la mesure est disponible                                                                                   */
/******************************************************************************************************************************/
 static gboolean Agent_get_memory_usage ( gdouble *virt_mem, gdouble *rss_mem )
  { FILE *statm = fopen ( "/proc/self/statm", "r" );
    unsigned long virt_pages;
    unsigned long rss_pages;
    long page_size;

    if (!statm) return(FALSE);
    gboolean retour = fscanf ( statm, "%lu %lu", &virt_pages, &rss_pages ) == 2;
    fclose ( statm );
    if (!retour) return(FALSE);

    page_size = sysconf ( _SC_PAGESIZE );
    if (page_size <= 0) return(FALSE);
    *virt_mem = (gdouble)virt_pages * page_size / 1024.0;
    *rss_mem = (gdouble)rss_pages * page_size / 1024.0;
    return(TRUE);
  }
/******************************************************************************************************************************/
/* Agent_loop: S'occupe de la telemetrie, de la comm périodique, de la vitesse de rotation                                    */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: aucune                                                                                                             */
/******************************************************************************************************************************/
 void Agent_loop ( struct ABLS_AGENT *agent )
  { if (!agent) return;

    Agent_process_signals ( agent );                                          /* Logs et dumps des signaux reçus entre-temps */

    static guint  tps_nbr_tour = 0;
    static time_t tps_next_update = 0;                                       /* Délai de calcul du nombre de tour par seconde */
    static guint  tps_delai = 10000;                 /* délai inhérent a l'atteinte de la cible du nombre de tour par seconde */

    gboolean mqtt_api_connected = Mqtt_is_connected ( agent->mqtt_api );
    if (mqtt_api_connected && !agent->mqtt_api_was_connected)
     { Agent_status_publish ( agent, TRUE, TRUE ); }
    agent->mqtt_api_was_connected = mqtt_api_connected;

    Agent_send_comm_to_master ( agent, agent->comm_status );

    guint now = Agent_signals_get_top();
/********************************************************* tour par secondes **************************************************/
    if ( tps_next_update <= now )                                                                    /* Toutes les 1 secondes */
     { agent->tps_value = tps_nbr_tour;
       tps_nbr_tour = 0;
       if(agent->tps_value > agent->tps_consigne)
        { tps_delai += 1000; } else if(tps_delai>0) { tps_delai -= 1000; }                        /* Ajustemet du délai d'attente */
       tps_next_update = now + 10;
     } else tps_nbr_tour++;
    g_usleep(tps_delai);

/********************************************************* Toutes les minutes *************************************************/
    if (agent->telemetrie_next_update == 0 || agent->telemetrie_next_update <= now )             /* Toutes les minutes + Init */
     { agent->telemetrie_next_update = now + 600;
       gdouble virt_mem;
       gdouble rss_mem;
       if (Agent_get_memory_usage ( &virt_mem, &rss_mem ))
        { Mqtt_Send_AI ( agent, agent->ai_rss_mem, rss_mem, TRUE );
          Mqtt_Send_AI ( agent, agent->ai_virt_mem, virt_mem, TRUE );
        }
       Mqtt_Send_AI ( agent, agent->ai_nbr_tour_par_sec, 1.0*agent->tps_value, TRUE );
       Mqtt_Send_AI ( agent, agent->ai_log_par_min, 1.0*Info_reset_nbr_log(), TRUE );
       Agent_status_publish ( agent, FALSE, TRUE );                                         /* Signe de vie seul, sans status */
     }
  }
/******************************************************************************************************************************/
/* Agent_is_ready: appelé au demarrage lorsque l'agent est pret                                                               */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: néant                                                                                                              */
/******************************************************************************************************************************/
 void Agent_is_ready ( struct ABLS_AGENT *agent )
  { if (!agent) return;

    Mqtt_start ( agent->mqtt_local );
    Mqtt_start ( agent->mqtt_api );
    Agent_status_push ( agent, "Agent is UP" );                          /* Status de base, jamais dépilé : la pile reste pleine */
  }
/******************************************************************************************************************************/
/* Agent_init: appelé par chaque agent, lors de son démarrage                                                                 */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: pointeur vers la structure initialisée                                                                             */
/******************************************************************************************************************************/
 struct ABLS_AGENT *Agent_init ( gchar *entete, gchar *agent_classe, gchar *agent_version, gint sizeof_vars, int argc, char **argv )
  { gchar chaine[128];
    setlocale( LC_ALL, "C" );                                            /* Pour le formattage correct des , . dans les float */

    Info_init ( entete, "agent_tech_id", LOG_INFO );
    Info( __func__, agent_classe, NULL, LOG_INFO, "Agent of class '%s' (version %s) is starting with ABLS_AGENT_LIBS_VERSION=%s",
          agent_classe, agent_version, ABLS_AGENT_LIBS_VERSION );
    Info( __func__, agent_classe, NULL, LOG_INFO, "User='%s', Group='%s'",
          getpwuid(getuid())->pw_name, getgrgid(getgid())->gr_name );
    gchar *current_dir = g_get_current_dir();
    Info( __func__, agent_classe, NULL, LOG_INFO, "Using directory '%s'", current_dir ? current_dir : "unknown" );
    g_free ( current_dir );

    struct ABLS_AGENT *agent = g_try_malloc0 ( sizeof(struct ABLS_AGENT) );
    if (!agent)
     { Info( __func__, agent_classe, NULL, LOG_ALERT, "Memory error trying to malloc struct ABLS_AGENT" );
       Agent_end_with_code ( agent, EXIT_FAILURE );
       return(NULL);
     }
    agent->argc          = argc;
    agent->argv          = argv;
    agent->agent_classe  = agent_classe;
    g_rw_lock_init ( &agent->status_stack_lock );

    Agent_enable_signals ( agent );
    Http_Init ( agent );

/*----------------------------------------------- Check de l'OS sous jacent --------------------------------------------------*/
    gchar *path_dnf = g_find_program_in_path ( "dnf" );
    agent->is_dnf = (path_dnf != NULL);
    g_free ( path_dnf );

    gchar *path_apt = g_find_program_in_path ( "apt" );
    agent->is_apt = (path_apt != NULL);
    g_free ( path_apt );

/*------------------------------------------------- Chargement de la config par défaut ---------------------------------------*/
    agent->local_config = Json_create();
    if (!agent->local_config)
     { Info( __func__, agent_classe, NULL, LOG_ALERT, "Memory error trying to malloc local config, exiting." );
       Agent_end_with_code ( agent, EXIT_FAILURE );                          /* Pas besoin de return : Agent_end fait un exit */
     }
    Json_add_int  ( agent->local_config, "log_level", LOG_INFO );                     /* Mise en place des valeurs par défaut */
    Json_add_bool ( agent->local_config, "dry_run", FALSE );
    Json_add_int  ( agent->local_config, "tps", 50 );                                       /* 50 tour par seconde par défaut */
    Json_add_string ( agent->local_config, "config_file", "/etc/abls/abls-agent.conf" );

/*---------------------------------------- apply ENV, FILE and CLI parameters ------------------------------------------------*/
    Config_apply_ENV  ( agent->local_config );                                                        /* Apply ENV parameters */
    Config_apply_FILE ( agent->local_config, Json_get_string ( agent->local_config, "config_file" ) );/* Apply file parameter */
    Config_add_parameter ( "domain-uuid",   "UUID",    "UUID du domaine",   CONFIG_STRING );
    Config_add_parameter ( "domain-secret", "SECRET",  "Secret du domaine", CONFIG_STRING );
    Config_add_parameter ( "server-uuid",   "UUID",    "UUID du serveur",   CONFIG_STRING );
    Config_add_parameter ( "agent-tech-id", "TECH_ID", "Agent tech_id",     CONFIG_STRING );
    Config_add_parameter ( "api-url",       "URL",     "URL de l'API",      CONFIG_STRING );
    Config_add_parameter ( "tps",           "TPS",     "Tour par seconde",  CONFIG_INT );
    Config_add_parameter ( "dry-run",       NULL,      "Do not really send Inputs or outputs", CONFIG_FLAG );
    Config_add_parameter ( "standalone",    NULL,      "Standalone mode, API disabled", CONFIG_FLAG );
    Config_add_parameter ( "master-hostname", "HOSTNAME", "Master hostname in standalone mode", CONFIG_STRING );
    Config_add_parameter ( "save",          NULL,      "Save local configuration to default config file", CONFIG_FLAG );
    Config_apply_ARGV ( agent->local_config, argc, argv );                                           /* Apply ARGV parameters */

/*------------------------------------------------- Config control -----------------------------------------------------------*/
    if (!Json_has_member( agent->local_config, "agent_tech_id" ))
     { Info( __func__, agent_classe, NULL, LOG_CRIT, "There is no 'agent_tech_id', in config, exiting." );
       printf ( "There is no 'agent_tech_id', in config, exiting.\n" );
       Agent_end_with_code ( agent, EXIT_FAILURE );                          /* Pas besoin de return : Agent_end fait un exit */
     }
    agent->agent_tech_id = Json_get_string ( agent->local_config, "agent_tech_id" );
    if (!String_is_valid_tech_id ( agent->agent_tech_id ))
     { Info( __func__, agent_classe, NULL, LOG_CRIT, "The configured 'agent_tech_id' is not valid, exiting." );
       printf ( "The configured 'agent_tech_id' is not valid, exiting.\n" );
       Agent_end_with_code ( agent, EXIT_FAILURE );
     }
    gchar config_file_with_tech_id[64];
    g_snprintf ( config_file_with_tech_id, sizeof(config_file_with_tech_id),
                 "/etc/abls/abls-agent-%s@%s.conf", agent->agent_classe, agent->agent_tech_id );
    Config_apply_FILE_if_missing ( agent->local_config, config_file_with_tech_id );                  /* Apply file parameters */

/*------------------------------------------------- If standalone mode -------------------------------------------------------*/
    agent->standalone = Json_get_bool ( agent->local_config, "standalone" );
    if ( agent->standalone == FALSE )
     { if (!Json_has_member( agent->local_config, "api_url" ))
        { Info( __func__, agent_classe, NULL, LOG_CRIT, "There is no 'api_url', in config, exiting." );
          Agent_end_with_code ( agent, EXIT_FAILURE );                       /* Pas besoin de return : Agent_end fait un exit */
        }

       if (!Json_has_member( agent->local_config, "server_uuid" ))
        { Info( __func__, agent_classe, NULL, LOG_NOTICE, "There is no 'server_uuid', creating one." );
          gchar server_uuid[37];  /* UUID is 36 characters + null terminator */
          UUID_New ( (gchar *)&server_uuid );
          Json_add_string ( agent->local_config, "server_uuid", server_uuid );
          Json_write_to_file ( Json_get_string ( agent->local_config, "config_file" ), agent->local_config ); /* Save the updated config with the new server_uuid */
        }

       if (!Json_has_member( agent->local_config, "domain_uuid" ))
        { Info( __func__, agent_classe, NULL, LOG_CRIT, "There is no 'domain_uuid', in config, exiting." );
          Agent_end_with_code ( agent, EXIT_FAILURE );                       /* Pas besoin de return : Agent_end fait un exit */
        }
       if (!UUID_is_valid ( Json_get_string ( agent->local_config, "domain_uuid" ) ))
        { Info( __func__, agent_classe, NULL, LOG_CRIT, "The configured 'domain_uuid' is not valid, exiting." );
          printf ( "The configured 'domain_uuid' is not valid, exiting.\n" );
          Agent_end_with_code ( agent, EXIT_FAILURE );
        }

       if (!Json_has_member( agent->local_config, "domain_secret" ))
        { Info( __func__, agent_classe, NULL, LOG_CRIT, "There is no 'domain_secret', in config, exiting." );
          Agent_end_with_code ( agent, EXIT_FAILURE );                       /* Pas besoin de return : Agent_end fait un exit */
        }
       if (!UUID_is_valid ( Json_get_string ( agent->local_config, "server_uuid" ) ))
        { Info( __func__, agent_classe, NULL, LOG_CRIT, "The configured 'server_uuid' is not valid, exiting." );
          printf ( "The configured 'server_uuid' is not valid, exiting.\n" );
          Agent_end_with_code ( agent, EXIT_FAILURE );
        }
      }

    if ( agent->standalone == TRUE )
     { if (!Json_has_member( agent->local_config, "master_hostname" ))
        { Info( __func__, agent_classe, NULL, LOG_CRIT, "There is no 'master_hostname', in config, exiting." );
          Agent_end_with_code ( agent, EXIT_FAILURE );                          /* Pas besoin de return : Agent_end fait un exit */
        }
     }
/*--------------------------------------------------- Sauvegarde de la conf --------------------------------------------------*/
    if (Json_has_member ( agent->local_config, "save" ) && Json_get_bool ( agent->local_config, "save" ))
     { if (getuid() != 0)                                                                      /* Must be root to save config */
        { printf ( "Must be root to save config to %s.\n", config_file_with_tech_id );
          Agent_end_with_code ( agent, EXIT_FAILURE );
        }
       Json_remove ( agent->local_config, "save" );
       if (!Json_write_to_file ( config_file_with_tech_id, agent->local_config ))
        { Info( __func__, agent_classe, NULL, LOG_ERR, "Unable to save local config to '%s'", config_file_with_tech_id );
          printf ( "Unable to save local config to '%s'\n", config_file_with_tech_id );
        }
       else
        { Info( __func__, agent_classe, NULL, LOG_NOTICE, "Local config saved to '%s'", config_file_with_tech_id );
          Run_shell ( "chown root:abls %s", config_file_with_tech_id );
          Run_shell ( "chmod 0640 %s", config_file_with_tech_id );
          printf ( "Local config saved to '%s'\n", config_file_with_tech_id );
        }
       Agent_end_with_code ( agent, EXIT_SUCCESS );                          /* Pas besoin de return : Agent_end fait un exit */
     }

    agent->api_url       = Json_get_string ( agent->local_config, "api_url" );
    agent->server_uuid   = Json_get_string ( agent->local_config, "server_uuid" );
    agent->domain_uuid   = Json_get_string ( agent->local_config, "domain_uuid" );
    agent->domain_secret = Json_get_string ( agent->local_config, "domain_secret" );
    agent->dry_run       = Json_get_bool   ( agent->local_config, "dry_run" );
    agent->tps_consigne  = Json_get_int    ( agent->local_config, "tps" );
    if (agent->tps_consigne <= 0 || agent->tps_consigne > G_MAXUINT)
     { Info( __func__, agent_classe, agent->agent_tech_id, LOG_WARNING, "Invalid 'tps' value; using default 50" );
       agent->tps_consigne = 50;
     }
    agent->Agent_run     = AGENT_IS_RUNNING;

    Json_to_log ( __func__, "local_config", agent->agent_tech_id, LOG_INFO, agent->local_config );            /* Print config */

    if (agent->dry_run) Info( __func__, agent_classe, agent->agent_tech_id, LOG_NOTICE, "Dry-run mode enabled." );

/*------------------------------------------------- Init ---------------------------------------------------------------------*/
    g_snprintf( chaine, sizeof(chaine), "W-%s", agent->agent_tech_id );                            /* Positionne le nom noyau */
    gchar *upper_name = g_ascii_strup ( chaine, -1 );
    prctl(PR_SET_NAME, upper_name, 0, 0, 0 );
    g_free(upper_name);

    if (sizeof_vars)
     { agent->vars = g_try_malloc0 ( sizeof_vars );
       if (!agent->vars)
        { Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_ALERT, "Memory error for vars, exiting." );
          Agent_end_with_code ( agent, EXIT_FAILURE );          /* Pas besoin de return : Agent_end fait un exit */
        }
     }
/*----------------------------------------- Connexion API pour récupérer la config distante ----------------------------------*/
    if ( agent->standalone == FALSE )
     { JsonNode *RootNode = Json_create();
       if (!RootNode)
        { Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_ALERT, "Memory error for POST_CONFIG, exiting." );
          Agent_end_with_code ( agent, EXIT_FAILURE );          /* Pas besoin de return : Agent_end fait un exit */
        }
       Json_add_string ( RootNode, "agent_classe",   agent->agent_classe );
       Json_add_string ( RootNode, "agent_tech_id",  agent->agent_tech_id );
       Json_add_string ( RootNode, "version",        agent_version );
       Json_add_int    ( RootNode, "start_time",     time(NULL) );
       agent->api_config = Http_Post_to_global_API ( agent, "/run/agent/config", RootNode );
       Json_unref ( RootNode );

       if (agent->api_config && Json_get_int ( agent->api_config, "http_code" ) == 200)
        { Info_change_log_level ( Json_get_int ( agent->api_config, "log_level" ) ); }
       else
        { Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_CRIT, "POST_CONFIG from API Failed. Unloading." );
          Agent_end_with_code ( agent, EXIT_FAILURE );
        }

       if (Json_has_member ( agent->api_config, "enable" ) && Json_get_bool ( agent->api_config, "enable" ) == FALSE)
        { Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_CRIT, "Agent disabled in API config. Unloading." );
          Agent_end_with_code ( agent, EXIT_SUCCESS );
        }

       if (Json_has_member ( agent->api_config, "log_facilities" ))
        { Info_set_facilities ( agent->agent_tech_id, agent->api_config, "log_facilities" ); }
     }
    Json_to_log ( __func__, "api_config", agent->agent_tech_id, LOG_INFO, agent->api_config );                /* Print config */

/*------------------------------------------------------ Ecoute du MQTT ------------------------------------------------------*/
    gchar mqtt_username[64];
    if (agent->standalone == FALSE)
     { g_snprintf ( mqtt_username, sizeof(mqtt_username), "%s-agent", agent->domain_uuid );
       agent->mqtt_api = Mqtt_init( "mqtt_api", agent->agent_tech_id, agent->agent_tech_id,
                                    Json_get_bool ( agent->api_config, "mqtt_over_ssl" ),
                                    Json_get_string ( agent->local_config, "mqtt_ca_file" ),
                                    Json_get_string ( agent->local_config, "mqtt_ca_path" ),
                                    mqtt_username, Json_get_string ( agent->api_config, "mqtt_password" ),
                                    Json_get_string ( agent->api_config, "mqtt_hostname" ),
                                    Json_get_int ( agent->api_config, "mqtt_port" ),
                                    Json_get_int ( agent->api_config, "mqtt_qos" )
                                  );
       Mqtt_subscribe ( agent->mqtt_api, "%s/AGENT/%s/TEST", agent->domain_uuid, agent->agent_tech_id );
       Mqtt_subscribe ( agent->mqtt_api, "%s/AGENT/%s/LOG",  agent->domain_uuid, agent->agent_tech_id );
       Mqtt_last_will ( agent->mqtt_api, "{ \"status\": \"dead\", \"alive\": false }",
                        "%s/AGENT/%s/STATUS", agent->domain_uuid, agent->agent_tech_id );
     }

    agent->mqtt_local = Mqtt_init( "mqtt_local", agent->agent_tech_id, agent->agent_tech_id,
                                   Json_get_bool ( agent->local_config, "mqtt_over_ssl" ),
                                   Json_get_string ( agent->local_config, "mqtt_ca_file" ),
                                   Json_get_string ( agent->local_config, "mqtt_ca_path" ),
                                   NULL, NULL, /* username/password */
                                   (agent->standalone ? Json_get_string ( agent->local_config, "master_hostname" )
                                                      : Json_get_string ( agent->api_config,   "master_hostname" ) ),
                                   1883,
                                   1 /* "mqtt_qos */
                                 );
    Mqtt_subscribe ( agent->mqtt_local, "SET_AO/%s/#", agent->agent_tech_id );
    Mqtt_subscribe ( agent->mqtt_local, "SET_DO/%s/#", agent->agent_tech_id );

/* ------------------------------------------------ Création des IOs -------------------------------------------------------- */
    agent->IOs = Json_create();
    if (!agent->IOs) { Agent_end_with_code ( agent, EXIT_FAILURE ); }
    Json_add_array ( agent->IOs, "IOs" );

    agent->ai_nbr_tour_par_sec = Mnemo_create_AI ( agent, "TOUR_PAR_SEC", "Nombre de tour par seconde", "t/s", AGENT_ARCHIVE_5_MIN );
    agent->ai_rss_mem          = Mnemo_create_AI ( agent, "MEMORY_RSS", "Mémoire RSS", "kB", AGENT_ARCHIVE_5_MIN );
    agent->ai_virt_mem         = Mnemo_create_AI ( agent, "MEMORY_VIRTUAL", "Mémoire virtuelle", "kB", AGENT_ARCHIVE_5_MIN );
    agent->ai_log_par_min      = Mnemo_create_AI ( agent, "LOG_PAR_MIN", "Logs par minute", "logs/min", AGENT_ARCHIVE_1_MIN );

    Mnemo_create_WATCHDOG ( agent, "IO_COMM", "Statut de la communication" );
    return ( agent );
  }
/******************************************************************************************************************************/
/* Agent_stop: appelé par chaque agent, lors de son arret                                                                     */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: néant                                                                                                              */
/******************************************************************************************************************************/
 static void Agent_stop ( struct ABLS_AGENT *agent )
  { if (!agent) return;

    Agent_disable_signals();
    Agent_send_comm_to_master ( agent, FALSE );
    Agent_status_publish ( agent, TRUE, FALSE );            /* Une déconnexion propre ne déclenche pas le testament du broker */
    g_usleep ( G_USEC_PER_SEC*1 );                                   /* Laisse partir les derniers messages avant déconnexion */
    Mqtt_stop ( agent->mqtt_api );
    Mqtt_stop ( agent->mqtt_local );
    if (agent->vars) { g_free(agent->vars); }
    Http_End ( agent );
    Json_unref ( agent->IOs );
    Json_unref ( agent->local_config );
    Json_unref ( agent->api_config );
    g_slist_free_full ( agent->status_stack, g_free );
    agent->status_stack = NULL;
    g_rw_lock_clear ( &agent->status_stack_lock );
  }
/******************************************************************************************************************************/
/* Agent_end_with_code: appelé par chaque agent, lors de son arret (public)                                                   */
/* Entrée: La structure afférente, le code retour                                                                             */
/* Sortie: néant, ne revient pas.                                                                                             */
/******************************************************************************************************************************/
 void Agent_end_with_code ( struct ABLS_AGENT *agent, gint code )
  { if (!agent) return;

    Agent_process_signals ( agent );                                                  /* Logs des signaux reçus avant l'arret */
    if (agent->Agent_run == AGENT_NEED_TO_RESTART && !Agent_signals_stop_requested())      /* Un signal d'arret annule le restart */
     { Agent_restart ( agent ); }                                                     /* ne revient pas, pas besoin de return */
    Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_NOTICE, "Agent is stopping." );
    Agent_status_stack_push ( agent, g_strdup_printf ( "Agent is stopped (%d)", code ) );            /* Publié par Agent_stop */
    Agent_stop ( agent );
    g_free(agent);
    exit(code);
  }
/******************************************************************************************************************************/
/* Agent_end: appelé par chaque agent, lors de son arret (public)                                                             */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: néant, ne revient pas.                                                                                             */
/******************************************************************************************************************************/
 void Agent_end ( struct ABLS_AGENT *agent )
  { Agent_end_with_code ( agent, EXIT_SUCCESS ); }
/******************************************************************************************************************************/
/* Agent_restart: appelé pour restarter le meme agent                                                                         */
/* Entrée: La structure afférente                                                                                             */
/* Sortie: néant, ne revient pas                                                                                              */
/******************************************************************************************************************************/
 void Agent_restart ( struct ABLS_AGENT *agent )
  { if (!agent) return;

    Info( __func__, agent->agent_classe, agent->agent_tech_id, LOG_NOTICE, "Agent is restarting." );
    Agent_status_stack_push ( agent, g_strdup ( "Agent is restarting" ) );                    /* Publié par Agent_stop */
    Agent_stop ( agent );
    gchar **argv = agent->argv;
    g_free(agent);
    execvpe ( argv[0], argv, environ );                                                                      /* Restart agent */
    exit(0);
  }
/******************************************************************************************************************************/
/* Agent_config_get_string: récupère une configuration de type chaîne de caractères                                           */
/* Entrée: La structure afférente et le nom de la configuration                                                               */
/* Sortie: néant                                                                                                              */
/******************************************************************************************************************************/
 gchar *Agent_config_get_string ( struct ABLS_AGENT *agent, gchar *name )
  { if (!agent) return(NULL);

    if (agent->api_config   && Json_has_member ( agent->api_config,   name )) return(Json_get_string ( agent->api_config, name ));
    if (agent->local_config && Json_has_member ( agent->local_config, name )) return(Json_get_string ( agent->local_config, name ));
    return(NULL);
  }
/******************************************************************************************************************************/
/* Agent_config_get_bool: récupère une configuration de type booléen                                                          */
/* Entrée: La structure afférente et le nom de la configuration                                                               */
/* Sortie: néant                                                                                                              */
/******************************************************************************************************************************/
 gboolean Agent_config_get_bool ( struct ABLS_AGENT *agent, gchar *name )
  { if (!agent) return(FALSE);

    if (agent->api_config   && Json_has_member ( agent->api_config,   name )) return(Json_get_bool ( agent->api_config, name ));
    if (agent->local_config && Json_has_member ( agent->local_config, name )) return(Json_get_bool ( agent->local_config, name ));
    return(FALSE);
  }
/******************************************************************************************************************************/
/* Agent_config_get_int: récupère une configuration de type entier                                                            */
/* Entrée: La structure afférente et le nom de la configuration                                                               */
/* Sortie: néant                                                                                                              */
/******************************************************************************************************************************/
 gint Agent_config_get_int ( struct ABLS_AGENT *agent, gchar *name )
  { if (!agent) return(0);

    if (agent->api_config   && Json_has_member ( agent->api_config,   name )) return(Json_get_int ( agent->api_config,   name ));
    if (agent->local_config && Json_has_member ( agent->local_config, name )) return(Json_get_int ( agent->local_config, name ));
    return(0);
  }
/******************************************************************************************************************************/
/* Agent_config_get_array: récupère une configuration de type tableau                                                        */
/* Entrée: La structure afférente et le nom de la configuration                                                               */
/* Sortie: le tableau                                                                                                         */
/******************************************************************************************************************************/
 JsonArray *Agent_config_get_array ( struct ABLS_AGENT *agent, gchar *name )
  { if (!agent) return(NULL);

    if (agent->api_config   && Json_has_member ( agent->api_config,   name )) return(Json_get_array ( agent->api_config,   name ));
    if (agent->local_config && Json_has_member ( agent->local_config, name )) return(Json_get_array ( agent->local_config, name ));
    return(NULL);
  }
/******************************************************************************************************************************/
/* Agent_config_get_array_length: nombre d'éléments d'un tableau de configuration                                             */
/* Entrée: La structure afférente et le nom de la configuration                                                               */
/* Sortie: le nombre d'éléments                                                                                               */
/******************************************************************************************************************************/
 guint Agent_config_get_array_length ( struct ABLS_AGENT *agent, gchar *name )
  { if (!agent) return(0);

    if (agent->api_config   && Json_has_member ( agent->api_config,   name )) return(Json_array_get_length ( agent->api_config,   name ));
    if (agent->local_config && Json_has_member ( agent->local_config, name )) return(Json_array_get_length ( agent->local_config, name ));
    return(0);
  }
/******************************************************************************************************************************/
/* Agent_config_foreach_array_element: parcourt un tableau de configuration                                                   */
/* Entrée: La structure afférente, le nom de la configuration, la fonction de callback et sa donnée                           */
/* Sortie: néant                                                                                                              */
/******************************************************************************************************************************/
 void Agent_config_foreach_array_element ( struct ABLS_AGENT *agent, gchar *name, JsonArrayForeach fonction, gpointer data )
  { if (!agent) return;

    if (agent->api_config   && Json_has_member ( agent->api_config,   name ))
     { Json_foreach_array_element ( agent->api_config,   name, fonction, data ); return; }
    if (agent->local_config && Json_has_member ( agent->local_config, name ))
     { Json_foreach_array_element ( agent->local_config, name, fonction, data ); }
  }
/******************************************************************************************************************************/
/* Agent_get_* / Agent_is_* : accesseurs à la structure opaque ABLS_AGENT                                                     */
/* Entrée: la structure afférente                                                                                             */
/* Sortie: le champ demandé, ou une valeur neutre si l'agent est NULL                                                         */
/******************************************************************************************************************************/
 gchar *Agent_get_tech_id ( struct ABLS_AGENT *agent )
  { if (!agent) return(NULL);
    return(agent->agent_tech_id);
  }

 gchar *Agent_get_classe ( struct ABLS_AGENT *agent )
  { if (!agent) return(NULL);
    return(agent->agent_classe);
  }

 gchar *Agent_get_server_uuid ( struct ABLS_AGENT *agent )
  { if (!agent) return(NULL);
    return(agent->server_uuid);
  }

 gchar *Agent_get_domain_uuid ( struct ABLS_AGENT *agent )
  { if (!agent) return(NULL);
    return(agent->domain_uuid);
  }

 void *Agent_get_vars ( struct ABLS_AGENT *agent )
  { if (!agent) return(NULL);
    return(agent->vars);
  }

 guint Agent_get_top ( struct ABLS_AGENT *agent )
  { if (!agent) return(0);
    return(Agent_signals_get_top());
  }

 gboolean Agent_is_running ( struct ABLS_AGENT *agent )
  { if (!agent) return(FALSE);
    return(agent->Agent_run == AGENT_IS_RUNNING && !Agent_signals_stop_requested());
  }

 gboolean Agent_is_apt ( struct ABLS_AGENT *agent )
  { if (!agent) return(FALSE);
    return(agent->is_apt);
  }

 gboolean Agent_is_dnf ( struct ABLS_AGENT *agent )
  { if (!agent) return(FALSE);
    return(agent->is_dnf);
  }
/*----------------------------------------------------------------------------------------------------------------------------*/
