#ifndef EAZYBUILD_SOURCES_H
#define EAZYBUILD_SOURCES_H

#include "eazybuild.h"

int ez_expand_source_pattern(const char *pattern, EzStrVec *out, EzStrVec *owned_strings);
int ez_collect_all_in(const char *dir, EzList extensions, EzStrVec *out, EzStrVec *owned_strings);

#endif
