#ifndef OC_TESTS_CORPUS_H
#define OC_TESTS_CORPUS_H

#include "test_harness.h"

/* Exports every program the tests compile when the OC_CORPUS_DIR environment variable is
 * set (see corpus.c); does nothing otherwise. */
void oc_corpus_init(const OcTestCtx *ctx);

#endif /* OC_TESTS_CORPUS_H */
