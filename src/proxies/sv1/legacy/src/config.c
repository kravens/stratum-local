#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static char *trim_whitespace(char *str)
{
    while (isspace((unsigned char)*str)) {
        str++;
    }
    if (*str == '\0') {
        return str;
    }
    char *end = str + strlen(str) - 1;
    while (end > str && isspace((unsigned char)*end)) {
        end--;
    }
    end[1] = '\0';
    return str;
}

static char *strip_quotes(char *str)
{
    size_t len = strlen(str);
    if (len >= 2) {
        if ((str[0] == '"' && str[len - 1] == '"') ||
            (str[0] == '\'' && str[len - 1] == '\'')) {
            str[len - 1] = '\0';
            return str + 1;
        }
    }
    return str;
}

void normalize_upstream_url(const char *in_url, char *out_url, size_t out_len)
{
    if (!in_url || !out_url || out_len == 0) return;

    if (strncmp(in_url, "zmq://", 6) == 0) {
        snprintf(out_url, out_len, "tcp://%s", in_url + 6);
    } else if (strncmp(in_url, "tcp://", 6) == 0 ||
               strncmp(in_url, "ipc://", 6) == 0 ||
               strncmp(in_url, "epgm://", 7) == 0 ||
               strncmp(in_url, "pgm://", 6) == 0) {
        snprintf(out_url, out_len, "%s", in_url);
    } else {
        snprintf(out_url, out_len, "tcp://%s", in_url);
    }
}

bool parse_endpoint(const char *endpoint, char *out_addr, size_t addr_len, uint16_t *out_port)
{
    if (!endpoint || !out_addr || addr_len == 0 || !out_port) {
        return false;
    }

    const char *p = endpoint;
    if (strncmp(p, "tcp://", 6) == 0) {
        p += 6;
    }

    /* Check if it's purely a port number */
    bool all_digits = true;
    for (size_t i = 0; p[i] != '\0'; i++) {
        if (!isdigit((unsigned char)p[i])) {
            all_digits = false;
            break;
        }
    }

    if (all_digits && p[0] != '\0') {
        snprintf(out_addr, addr_len, "0.0.0.0");
        *out_port = (uint16_t)atoi(p);
        return true;
    }

    /* Check for host:port or :port */
    const char *colon = strrchr(p, ':');
    if (colon) {
        size_t hlen = (size_t)(colon - p);
        if (hlen == 0) {
            snprintf(out_addr, addr_len, "0.0.0.0");
        } else {
            if (hlen >= addr_len) hlen = addr_len - 1;
            memcpy(out_addr, p, hlen);
            out_addr[hlen] = '\0';
        }
        *out_port = (uint16_t)atoi(colon + 1);
        return true;
    }

    /* Host only */
    snprintf(out_addr, addr_len, "%s", p);
    *out_port = 0;
    return true;
}

void config_set_defaults(proxy_config_t *cfg)
{
    if (!cfg) return;

    memset(cfg, 0, sizeof(*cfg));

    cfg->upstream_submit[0] = '\0';
    cfg->upstream_job[0] = '\0';
    snprintf(cfg->upstream_identity, sizeof(cfg->upstream_identity), "stratum_zmq_proxy");
    cfg->upstream_backup_submit[0] = '\0';
    cfg->upstream_backup_job[0] = '\0';

    cfg->listen_zmq_router[0] = '\0';
    cfg->listen_zmq_pub[0] = '\0';
    cfg->listen_zmq_pub_port = 0;
    snprintf(cfg->listen_zmq_unicast, sizeof(cfg->listen_zmq_unicast), "tcp://0.0.0.0:5555");
    cfg->listen_zmq_multicast[0] = '\0';
    snprintf(cfg->listen_stratum_v1, sizeof(cfg->listen_stratum_v1), "0.0.0.0:3333");
    cfg->metrics_port = 9100;

    vardiff_default_config(&cfg->vardiff);
    cfg->vardiff.target_share_time_sec = 15.0;
    cfg->vardiff.min_difficulty = 16384.0;
    cfg->vardiff.max_difficulty = 16777216.0;
    cfg->vardiff.retarget_interval_sec = 30.0;

    cfg->tenant_count = 0;
}

typedef enum {
    SEC_NONE = 0,
    SEC_UPSTREAM,
    SEC_SERVER,
    SEC_DOWNSTREAM_ZMQ,
    SEC_DOWNSTREAM_SV1,
    SEC_VARDIFF,
    SEC_TELEMETRY,
    SEC_TENANT
} section_type_t;

bool config_load(const char *path, proxy_config_t *cfg)
{
    if (!path || !cfg) return false;

    config_set_defaults(cfg);

    FILE *fp = fopen(path, "r");
    if (!fp) {
        return false;
    }

    char line[1024];
    section_type_t current_sec = SEC_NONE;
    tenant_config_t *current_tenant = NULL;

    while (fgets(line, sizeof(line), fp)) {
        char *p = trim_whitespace(line);

        /* Skip empty lines and comment lines */
        if (*p == '\0' || *p == '#' || *p == ';') {
            continue;
        }

        /* Check section header [section] */
        if (*p == '[') {
            char *end_bracket = strchr(p, ']');
            if (!end_bracket) continue;
            *end_bracket = '\0';
            char *sec_name = trim_whitespace(p + 1);

            if (strcasecmp(sec_name, "upstream") == 0) {
                current_sec = SEC_UPSTREAM;
                current_tenant = NULL;
            } else if (strcasecmp(sec_name, "server") == 0) {
                current_sec = SEC_SERVER;
                current_tenant = NULL;
            } else if (strcasecmp(sec_name, "downstream_zmq") == 0 ||
                       strcasecmp(sec_name, "downstream-zmq") == 0) {
                current_sec = SEC_DOWNSTREAM_ZMQ;
                current_tenant = NULL;
            } else if (strcasecmp(sec_name, "downstream_sv1") == 0 ||
                       strcasecmp(sec_name, "downstream-sv1") == 0) {
                current_sec = SEC_DOWNSTREAM_SV1;
                current_tenant = NULL;
            } else if (strcasecmp(sec_name, "vardiff") == 0) {
                current_sec = SEC_VARDIFF;
                current_tenant = NULL;
            } else if (strcasecmp(sec_name, "telemetry") == 0) {
                current_sec = SEC_TELEMETRY;
                current_tenant = NULL;
            } else if (strncasecmp(sec_name, "tenant:", 7) == 0 ||
                       strncasecmp(sec_name, "tenant.", 7) == 0) {
                current_sec = SEC_TENANT;
                char *tname = trim_whitespace(sec_name + 7);

                /* Look up or allocate tenant */
                current_tenant = NULL;
                for (size_t i = 0; i < cfg->tenant_count; i++) {
                    if (strcmp(cfg->tenants[i].name, tname) == 0) {
                        current_tenant = &cfg->tenants[i];
                        break;
                    }
                }
                if (!current_tenant && cfg->tenant_count < MAX_TENANTS) {
                    current_tenant = &cfg->tenants[cfg->tenant_count++];
                    memset(current_tenant, 0, sizeof(*current_tenant));
                    snprintf(current_tenant->name, sizeof(current_tenant->name), "%s", tname);
                }
            } else if (strcasecmp(sec_name, "tenant") == 0) {
                current_sec = SEC_TENANT;
                if (cfg->tenant_count < MAX_TENANTS) {
                    current_tenant = &cfg->tenants[cfg->tenant_count++];
                    memset(current_tenant, 0, sizeof(*current_tenant));
                } else {
                    current_tenant = NULL;
                }
            } else {
                current_sec = SEC_NONE;
                current_tenant = NULL;
            }
            continue;
        }

        /* Parse key = value */
        char *eq = strchr(p, '=');
        if (!eq) continue;

        *eq = '\0';
        char *key = trim_whitespace(p);
        char *val = strip_quotes(trim_whitespace(eq + 1));

        switch (current_sec) {
        case SEC_UPSTREAM:
            if (strcasecmp(key, "submit_endpoint") == 0 || strcasecmp(key, "upstream_submit") == 0) {
                normalize_upstream_url(val, cfg->upstream_submit, sizeof(cfg->upstream_submit));
            } else if (strcasecmp(key, "job_endpoint") == 0 || strcasecmp(key, "upstream_job") == 0) {
                normalize_upstream_url(val, cfg->upstream_job, sizeof(cfg->upstream_job));
            } else if (strcasecmp(key, "url") == 0 || strcasecmp(key, "upstream_primary") == 0) {
                normalize_upstream_url(val, cfg->upstream_submit, sizeof(cfg->upstream_submit));
                if (!cfg->upstream_job[0]) {
                    normalize_upstream_url(val, cfg->upstream_job, sizeof(cfg->upstream_job));
                }
            } else if (strcasecmp(key, "identity") == 0 || strcasecmp(key, "user_identity") == 0) {
                snprintf(cfg->upstream_identity, sizeof(cfg->upstream_identity), "%s", val);
            } else if (strcasecmp(key, "backup_submit") == 0) {
                normalize_upstream_url(val, cfg->upstream_backup_submit, sizeof(cfg->upstream_backup_submit));
            } else if (strcasecmp(key, "backup_job") == 0) {
                normalize_upstream_url(val, cfg->upstream_backup_job, sizeof(cfg->upstream_backup_job));
            }
            break;

        case SEC_SERVER:
        case SEC_DOWNSTREAM_ZMQ:
            if (strcasecmp(key, "router_endpoint") == 0 || strcasecmp(key, "listen_zmq_router") == 0) {
                snprintf(cfg->listen_zmq_router, sizeof(cfg->listen_zmq_router), "%s", val);
            } else if (strcasecmp(key, "pub_endpoint") == 0 || strcasecmp(key, "listen_zmq_pub") == 0) {
                snprintf(cfg->listen_zmq_pub, sizeof(cfg->listen_zmq_pub), "%s", val);
            } else if (strcasecmp(key, "pub_port") == 0 || strcasecmp(key, "listen_zmq_pub_port") == 0) {
                cfg->listen_zmq_pub_port = (uint16_t)atoi(val);
            } else if (strcasecmp(key, "listen_zmq_unicast") == 0) {
                snprintf(cfg->listen_zmq_unicast, sizeof(cfg->listen_zmq_unicast), "%s", val);
            } else if (strcasecmp(key, "listen_zmq_multicast") == 0) {
                snprintf(cfg->listen_zmq_multicast, sizeof(cfg->listen_zmq_multicast), "%s", val);
            } else if (strcasecmp(key, "listen_stratum_v1") == 0) {
                snprintf(cfg->listen_stratum_v1, sizeof(cfg->listen_stratum_v1), "%s", val);
            } else if (strcasecmp(key, "metrics_port") == 0) {
                cfg->metrics_port = (uint16_t)atoi(val);
            }
            break;

        case SEC_DOWNSTREAM_SV1:
            if (strcasecmp(key, "listen") == 0 || strcasecmp(key, "listen_stratum_v1") == 0) {
                snprintf(cfg->listen_stratum_v1, sizeof(cfg->listen_stratum_v1), "%s", val);
            } else if (strcasecmp(key, "enabled") == 0) {
                if (strcasecmp(val, "false") == 0 || strcmp(val, "0") == 0 || strcasecmp(val, "no") == 0) {
                    cfg->listen_stratum_v1[0] = '\0';
                }
            }
            break;

        case SEC_TELEMETRY:
            if (strcasecmp(key, "metrics_port") == 0) {
                cfg->metrics_port = (uint16_t)atoi(val);
            }
            break;

        case SEC_VARDIFF:
            if (strcasecmp(key, "target_share_time_sec") == 0) {
                cfg->vardiff.target_share_time_sec = atof(val);
            } else if (strcasecmp(key, "min_difficulty") == 0) {
                cfg->vardiff.min_difficulty = atof(val);
            } else if (strcasecmp(key, "max_difficulty") == 0) {
                cfg->vardiff.max_difficulty = atof(val);
            } else if (strcasecmp(key, "retarget_interval_sec") == 0) {
                cfg->vardiff.retarget_interval_sec = atof(val);
            } else if (strcasecmp(key, "variance_tolerance") == 0) {
                cfg->vardiff.variance_tolerance = atof(val);
            } else if (strcasecmp(key, "ema_alpha") == 0) {
                cfg->vardiff.ema_alpha = atof(val);
            }
            break;

        case SEC_TENANT:
            if (!current_tenant) break;
            if (strcasecmp(key, "name") == 0) {
                snprintf(current_tenant->name, sizeof(current_tenant->name), "%s", val);
            } else if (strcasecmp(key, "routing_port_zmq") == 0) {
                current_tenant->routing_port_zmq = (uint16_t)atoi(val);
            } else if (strcasecmp(key, "routing_port_sv1") == 0) {
                current_tenant->routing_port_sv1 = (uint16_t)atoi(val);
            } else if (strcasecmp(key, "worker_prefix_match") == 0) {
                snprintf(current_tenant->worker_prefix_match, sizeof(current_tenant->worker_prefix_match), "%s", val);
            } else if (strcasecmp(key, "upstream_primary") == 0) {
                normalize_upstream_url(val, current_tenant->upstream_primary, sizeof(current_tenant->upstream_primary));
            } else if (strcasecmp(key, "upstream_backup") == 0) {
                normalize_upstream_url(val, current_tenant->upstream_backup, sizeof(current_tenant->upstream_backup));
            }
            break;

        default:
            break;
        }
    }

    fclose(fp);
    return true;
}
