/* Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef APR_COMPILER_H
#define APR_COMPILER_H

/* Compiler helpers for APR's own code (not installed, no API) */

/**
 * Compile-time assertion, where a declaration may be.
 * @param predicate A constant expression: the build fails when it's false
 * @param errstring A string literal, the message for the compilers that
 *                  show it
 * @remark Used as a declaration: APR__STATIC_ASSERT(predicate, "message");
 */
#if defined(__cplusplus) && (__cplusplus >= 201103L || \
                             (defined(_MSC_VER) && _MSC_VER >= 1600))
#define APR__STATIC_ASSERT(predicate, errstring) \
    static_assert(predicate, errstring)
#elif !defined(__cplusplus) && defined(__GNUC__) \
      && (__GNUC__ > 4 || (__GNUC__ == 4 && __GNUC_MINOR__ >= 6))
/* Also before C11, quietly (-pedantic) */
#define APR__STATIC_ASSERT(predicate, errstring) \
    __extension__ _Static_assert(predicate, errstring)
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) \
      && __STDC_VERSION__ >= 201112L
#define APR__STATIC_ASSERT(predicate, errstring) \
    _Static_assert(predicate, errstring)
#elif !defined(__cplusplus) && defined(__has_extension)
#if __has_extension(c_static_assert)
/* clang, also before C11 */
#define APR__STATIC_ASSERT(predicate, errstring) \
    __extension__ _Static_assert(predicate, errstring)
#endif
#endif
#ifndef APR__STATIC_ASSERT
/* The same compatible prototype for every true predicate, an invalid one
 * (an array of negative size) for a false one; nothing is defined, and a
 * prototype unused at block scope is not warned about.  errstring must be
 * a string literal (concatenated with ""), as with _Static_assert.
 */
#define APR__STATIC_ASSERT(predicate, errstring) \
    extern void apr__static_assert(char [(predicate) ? 1 : -1], \
                                   char [sizeof("" errstring) ? 1 : 1])
#endif

#endif /* APR_COMPILER_H */
