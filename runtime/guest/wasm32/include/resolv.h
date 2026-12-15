#ifndef _VMIA_RESOLV_H
#define _VMIA_RESOLV_H

#include <netinet/in.h>
#include <arpa/nameser.h>

#ifdef __cplusplus
extern "C" {
#endif

struct __res_state {
    int retrans;
    int retry;
    unsigned long options;
    int nscount;
};
typedef struct __res_state *res_state;

int res_init(void);
int res_query(const char *dname, int class_id, int type, unsigned char *answer, int anslen);
int res_search(const char *dname, int class_id, int type, unsigned char *answer, int anslen);
int res_ninit(res_state statp);
void res_nclose(res_state statp);
int res_nquery(res_state statp, const char *dname, int class_id, int type, unsigned char *answer, int anslen);
int dn_expand(const unsigned char *msg, const unsigned char *eomorig,
              const unsigned char *comp_dn, char *exp_dn, int length);

#ifdef __cplusplus
}
#endif

#endif
