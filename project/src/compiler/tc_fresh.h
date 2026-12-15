#ifndef TC_FRESH_H
#define TC_FRESH_H

#include "tc_an_in.h"

int tc_fresh_closed(const tc_ops *p, const tc_ops_body *b);
int tc_fresh_call(const tc_ops *p, const tc_ops_body *b, const tc_op *o);
int tc_fresh_published_init(const tc_ops_body *b, const an_obj *v);
int tc_fresh_root(const an_walk *w, uint32_t obj);
int tc_fresh_destination(tc_an *an, const tc_ops_body *b, const an_facts *f, uint32_t obj);
void tc_fresh_check(tc_an *an);

#endif
