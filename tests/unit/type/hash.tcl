start_server {tags {"hash"}} {
    test {HSET/HLEN - Small hash creation} {
        array set smallhash {}
        for {set i 0} {$i < 8} {incr i} {
            set key __avoid_collisions__[randstring 0 8 alpha]
            set val __avoid_collisions__[randstring 0 8 alpha]
            if {[info exists smallhash($key)]} {
                incr i -1
                continue
            }
            r hset smallhash $key $val
            set smallhash($key) $val
        }
        list [r hlen smallhash]
    } {8}

    test {Is the small hash encoded with a listpack?} {
        assert_encoding listpack smallhash
    }

    proc create_hash {key entries} {
        r del $key
        foreach entry $entries {
            r hset $key [lindex $entry 0] [lindex $entry 1]
        }
    }

    proc get_keys {l} {
        set res {}
        foreach entry $l {
            set key [lindex $entry 0]
            lappend res $key
        }
        return $res
    }

    foreach {type contents} "listpack {{a 1} {b 2} {c 3}} hashtable {{a 1} {b 2} {[randstring 70 90 alpha] 3}}" {
        set original_max_value [lindex [r config get hash-max-ziplist-value] 1]
        r config set hash-max-ziplist-value 10
        create_hash myhash $contents
        assert_encoding $type myhash

        # coverage for objectComputeSize
        assert_morethan [memory_usage myhash] 0

        test "HRANDFIELD - $type" {
            unset -nocomplain myhash
            array set myhash {}
            for {set i 0} {$i < 100} {incr i} {
                set key [r hrandfield myhash]
                set myhash($key) 1
            }
            assert_equal [lsort [get_keys $contents]] [lsort [array names myhash]]
        }
        r config set hash-max-ziplist-value $original_max_value
    }

    test "HRANDFIELD with RESP3" {
        r hello 3
        set res [r hrandfield myhash 3 withvalues]
        assert_equal [llength $res] 3
        assert_equal [llength [lindex $res 1]] 2

        set res [r hrandfield myhash 3]
        assert_equal [llength $res] 3
        assert_equal [llength [lindex $res 1]] 1
        r hello 2
    }

    test "HRANDFIELD count of 0 is handled correctly" {
        r hrandfield myhash 0
    } {}

    test "HRANDFIELD count overflow" {
        r hmset myhash a 1
        assert_error {*value is out of range*} {r hrandfield myhash -9223372036854770000 withvalues}
        assert_error {*value is out of range*} {r hrandfield myhash -9223372036854775808 withvalues}
        assert_error {*value is out of range*} {r hrandfield myhash -9223372036854775808}
    } {}

    test "HRANDFIELD with <count> on case variants of one field" {
        r del ordinary{t} variants{t}
        set ordinary {}
        set variants {}
        # The variants are 10000 distinct spellings of "aaaaaaaaaaaaaa" in mixed case.
        for {set i 0} {$i < 10000} {incr i} {
            binary scan [binary format I $i] B32 bits
            lappend ordinary x[format %013d $i] 1
            lappend variants [string map {0 a 1 A} [string range $bits 18 end]] 1
        }
        r hset ordinary{t} {*}$ordinary
        r hset variants{t} {*}$variants

        # Take the fastest of several runs so one stall on a slow host does not fail the test.
        foreach key {ordinary variants} {
            set ${key}_usec {}
            for {set j 0} {$j < 3} {incr j} {
                r config resetstat
                r hrandfield $key{t} 5000
                regexp {usec=(\d+)} [cmdrstat hrandfield r] _ usec
                lappend ${key}_usec $usec
            }
        }
        set ordinary_usec [tcl::mathfunc::min {*}$ordinary_usec]
        set variants_usec [tcl::mathfunc::min {*}$variants_usec]
        r del ordinary{t} variants{t}
        assert_lessthan $variants_usec [expr {10 * $ordinary_usec + 100000}]
    } {} {needs:config-resetstat}

    test "HRANDFIELD with <count> against nonexistent key" {
        r hrandfield nonexisting_key 100
    } {}

    # Make sure we can distinguish between an empty array and a null response
    r readraw 1

    test "HRANDFIELD count of 0 is handled correctly - emptyarray" {
        r hrandfield myhash 0
    } {*0}

    test "HRANDFIELD with <count> against nonexistent key - emptyarray" {
        r hrandfield nonexisting_key 100
    } {*0}

    r readraw 0

    foreach {type contents} "
        hashtable {{a 1} {b 2} {c 3} {d 4} {e 5} {6 f} {7 g} {8 h} {9 i} {[randstring 70 90 alpha] 10}}
        listpack {{a 1} {b 2} {c 3} {d 4} {e 5} {6 f} {7 g} {8 h} {9 i} {10 j}} " {
        test "HRANDFIELD with <count> - $type" {
            set original_max_value [lindex [r config get hash-max-ziplist-value] 1]
            r config set hash-max-ziplist-value 10
            create_hash myhash $contents
            assert_encoding $type myhash

            # create a dict for easy lookup
            set mydict [dict create {*}[r hgetall myhash]]

            # We'll stress different parts of the code, see the implementation
            # of HRANDFIELD for more information, but basically there are
            # four different code paths.

            # PATH 1: Use negative count.

            # 1) Check that it returns repeated elements with and without values.
            set res [r hrandfield myhash -20]
            assert_equal [llength $res] 20
            set res [r hrandfield myhash -1001]
            assert_equal [llength $res] 1001
            # again with WITHVALUES
            set res [r hrandfield myhash -20 withvalues]
            assert_equal [llength $res] 40
            set res [r hrandfield myhash -1001 withvalues]
            assert_equal [llength $res] 2002

            # Test random uniform distribution
            # df = 9, 40 means 0.00001 probability
            set res [r hrandfield myhash -1000]
            assert_lessthan [chi_square_value $res] 40

            # 2) Check that all the elements actually belong to the original hash.
            foreach {key val} $res {
                assert {[dict exists $mydict $key]}
            }

            # 3) Check that eventually all the elements are returned.
            #    Use both WITHVALUES and without
            unset -nocomplain auxset
            set iterations 1000
            while {$iterations != 0} {
                incr iterations -1
                if {[expr {$iterations % 2}] == 0} {
                    set res [r hrandfield myhash -3 withvalues]
                    foreach {key val} $res {
                        dict append auxset $key $val
                    }
                } else {
                    set res [r hrandfield myhash -3]
                    foreach key $res {
                        dict append auxset $key $val
                    }
                }
                if {[lsort [dict keys $mydict]] eq
                    [lsort [dict keys $auxset]]} {
                    break;
                }
            }
            assert {$iterations != 0}

            # PATH 2: positive count (unique behavior) with requested size
            # equal or greater than set size.
            foreach size {10 20} {
                set res [r hrandfield myhash $size]
                assert_equal [llength $res] 10
                assert_equal [lsort $res] [lsort [dict keys $mydict]]

                # again with WITHVALUES
                set res [r hrandfield myhash $size withvalues]
                assert_equal [llength $res] 20
                assert_equal [lsort $res] [lsort $mydict]
            }

            # PATH 3: Ask almost as elements as there are in the set.
            # In this case the implementation will duplicate the original
            # set and will remove random elements up to the requested size.
            #
            # PATH 4: Ask a number of elements definitely smaller than
            # the set size.
            #
            # We can test both the code paths just changing the size but
            # using the same code.
            foreach size {8 2} {
                set res [r hrandfield myhash $size]
                assert_equal [llength $res] $size
                # again with WITHVALUES
                set res [r hrandfield myhash $size withvalues]
                assert_equal [llength $res] [expr {$size * 2}]

                # 1) Check that all the elements actually belong to the
                # original set.
                foreach ele [dict keys $res] {
                    assert {[dict exists $mydict $ele]}
                }

                # 2) Check that eventually all the elements are returned.
                #    Use both WITHVALUES and without
                unset -nocomplain auxset
                unset -nocomplain allkey
                set iterations [expr {1000 / $size}]
                set all_ele_return false
                while {$iterations != 0} {
                    incr iterations -1
                    if {[expr {$iterations % 2}] == 0} {
                        set res [r hrandfield myhash $size withvalues]
                        foreach {key value} $res {
                            dict append auxset $key $value
                            lappend allkey $key
                        }
                    } else {
                        set res [r hrandfield myhash $size]
                        foreach key $res {
                            dict append auxset $key
                            lappend allkey $key
                        }
                    }
                    if {[lsort [dict keys $mydict]] eq
                        [lsort [dict keys $auxset]]} {
                        set all_ele_return true
                    }
                }
                assert_equal $all_ele_return true
                # df = 9, 40 means 0.00001 probability
                assert_lessthan [chi_square_value $allkey] 40
            }
        }
        r config set hash-max-ziplist-value $original_max_value
    }


    test {HSET/HLEN - Big hash creation} {
        array set bighash {}
        for {set i 0} {$i < 1024} {incr i} {
            set key __avoid_collisions__[randstring 0 8 alpha]
            set val __avoid_collisions__[randstring 0 8 alpha]
            if {[info exists bighash($key)]} {
                incr i -1
                continue
            }
            r hset bighash $key $val
            set bighash($key) $val
        }
        list [r hlen bighash]
    } {1024}

    test {Is the big hash encoded with an hash table?} {
        assert_encoding hashtable bighash
    }

    test {HGET against the small hash} {
        set err {}
        foreach k [array names smallhash *] {
            if {$smallhash($k) ne [r hget smallhash $k]} {
                set err "$smallhash($k) != [r hget smallhash $k]"
                break
            }
        }
        set _ $err
    } {}

    test {HGET against the big hash} {
        set err {}
        foreach k [array names bighash *] {
            if {$bighash($k) ne [r hget bighash $k]} {
                set err "$bighash($k) != [r hget bighash $k]"
                break
            }
        }
        set _ $err
    } {}

    test {HGET against nonexistent key} {
        set rv {}
        lappend rv [r hget smallhash __123123123__]
        lappend rv [r hget bighash __123123123__]
        set _ $rv
    } {{} {}}

    test {HSET in update and insert mode} {
        set rv {}
        set k [lindex [array names smallhash *] 0]
        lappend rv [r hset smallhash $k newval1]
        set smallhash($k) newval1
        lappend rv [r hget smallhash $k]
        lappend rv [r hset smallhash __foobar123__ newval]
        set k [lindex [array names bighash *] 0]
        lappend rv [r hset bighash $k newval2]
        set bighash($k) newval2
        lappend rv [r hget bighash $k]
        lappend rv [r hset bighash __foobar123__ newval]
        lappend rv [r hdel smallhash __foobar123__]
        lappend rv [r hdel bighash __foobar123__]
        set _ $rv
    } {0 newval1 1 0 newval2 1 1 1}

    test {HSETNX target key missing - small hash} {
        r hsetnx smallhash __123123123__ foo
        r hget smallhash __123123123__
    } {foo}

    test {HSETNX target key exists - small hash} {
        r hsetnx smallhash __123123123__ bar
        set result [r hget smallhash __123123123__]
        r hdel smallhash __123123123__
        set _ $result
    } {foo}

    test {HSETNX target key missing - big hash} {
        r hsetnx bighash __123123123__ foo
        r hget bighash __123123123__
    } {foo}

    test {HSETNX target key exists - big hash} {
        r hsetnx bighash __123123123__ bar
        set result [r hget bighash __123123123__]
        r hdel bighash __123123123__
        set _ $result
    } {foo}

    test {HSET/HMSET wrong number of args} {
        assert_error {*wrong number of arguments for 'hset' command} {r hset smallhash key1 val1 key2}
        assert_error {*wrong number of arguments for 'hmset' command} {r hmset smallhash key1 val1 key2}
    }

    test {HMSET - small hash} {
        set args {}
        foreach {k v} [array get smallhash] {
            set newval [randstring 0 8 alpha]
            set smallhash($k) $newval
            lappend args $k $newval
        }
        r hmset smallhash {*}$args
    } {OK}

    test {HMSET - big hash} {
        set args {}
        foreach {k v} [array get bighash] {
            set newval [randstring 0 8 alpha]
            set bighash($k) $newval
            lappend args $k $newval
        }
        r hmset bighash {*}$args
    } {OK}

    # With at least 4 fields, a listpack is searched for all of them at once.
    test {HMGET, SMISMEMBER and ZMSCORE reply the same for a listpack and a hashtable} {
        set pairs {}
        for {set j 0} {$j < 100} {incr j} {
            # Integers, short strings, and strings longer than a machine word.
            set name [lindex [list $j "f$j" "a-longer-field-name:$j" "-$j$j"] [expr {$j % 4}]]
            lappend pairs $name $j
        }
        foreach key {h_lp h_ht s_lp s_ht z_lp z_ht} { r del $key }
        foreach {f v} $pairs {
            foreach enc {lp ht} {
                r hset h_$enc $f $v
                r sadd s_$enc $f
                r zadd z_$enc $v $f
            }
        }
        r hset h_ht big [string repeat x 100]
        r sadd s_ht [string repeat x 200]
        r zadd z_ht 1 [string repeat x 200]
        foreach key {h s z} {
            assert_encoding listpack ${key}_lp
        }
        assert_encoding hashtable h_ht
        assert_encoding hashtable s_ht
        assert_encoding btree z_ht

        set names [dict keys $pairs]
        for {set j 0} {$j < 100} {incr j} {
            # A mix of existing, missing and repeated names.
            set args {}
            set n [expr {1 + int(rand() * 12)}]
            for {set k 0} {$k < $n} {incr k} {
                set name [lindex $names [expr {int(rand() * 100)}]]
                if {rand() < 0.3} { append name x }
                lappend args $name
                if {rand() < 0.1} { lappend args $name }
            }
            assert_equal [r hmget h_ht {*}$args] [r hmget h_lp {*}$args] $args
            assert_equal [r smismember s_ht {*}$args] [r smismember s_lp {*}$args] $args
            assert_equal [r zmscore z_ht {*}$args] [r zmscore z_lp {*}$args] $args
        }

        # More names than are searched at once.
        set args {}
        for {set j 0} {$j < 600} {incr j} {
            lappend args [lindex $names [expr {$j % 100}]] "missing$j"
        }
        assert_equal [r hmget h_ht {*}$args] [r hmget h_lp {*}$args]
        assert_equal [r smismember s_ht {*}$args] [r smismember s_lp {*}$args]
        assert_equal [r zmscore z_ht {*}$args] [r zmscore z_lp {*}$args]
    }

    test {HSET with many fields creates a listpack} {
        r del myhash
        set pairs {}
        for {set j 0} {$j < 100} {incr j} {
            lappend pairs "f$j" $j
        }
        assert_equal 100 [r hset myhash {*}$pairs]
        assert_encoding listpack myhash
        assert_equal $pairs [r hgetall myhash]
        # Overwrite half of them and add some.
        assert_equal 2 [r hset myhash f0 a new1 b f99 c new2 d f50 e]
        assert_equal 102 [r hlen myhash]
        assert_equal {a b c d e} [r hmget myhash f0 new1 f99 new2 f50]
    }

    test {HSET with a repeated field creates it once} {
        r del myhash
        assert_equal 4 [r hset myhash a 1 b 2 a 3 c 4 d 5 b 6]
        assert_encoding listpack myhash
        assert_equal {a 3 b 6 c 4 d 5} [r hgetall myhash]
    }

    test {HMGET against nonexistent key and fields} {
        set rv {}
        lappend rv [r hmget nonexistent __123123123__ __456456456__]
        lappend rv [r hmget smallhash __123123123__ __456456456__]
        lappend rv [r hmget bighash __123123123__ __456456456__]
        set _ $rv
    } {{{} {}} {{} {}} {{} {}}}

    test {Hash commands against wrong type} {
        r set wrongtype somevalue
        assert_error "WRONGTYPE Operation against a key*" {r hmget wrongtype field1 field2}
        assert_error "WRONGTYPE Operation against a key*" {r hrandfield wrongtype}
        assert_error "WRONGTYPE Operation against a key*" {r hget wrongtype field1}
        assert_error "WRONGTYPE Operation against a key*" {r hgetall wrongtype}
        assert_error "WRONGTYPE Operation against a key*" {r hdel wrongtype field1}
        assert_error "WRONGTYPE Operation against a key*" {r hincrby wrongtype field1 2}
        assert_error "WRONGTYPE Operation against a key*" {r hincrbyfloat wrongtype field1 2.5}
        assert_error "WRONGTYPE Operation against a key*" {r hstrlen wrongtype field1}
        assert_error "WRONGTYPE Operation against a key*" {r hvals wrongtype}
        assert_error "WRONGTYPE Operation against a key*" {r hkeys wrongtype}
        assert_error "WRONGTYPE Operation against a key*" {r hexists wrongtype field1}
        assert_error "WRONGTYPE Operation against a key*" {r hset wrongtype field1 val1}
        assert_error "WRONGTYPE Operation against a key*" {r hmset wrongtype field1 val1 field2 val2}
        assert_error "WRONGTYPE Operation against a key*" {r hsetnx wrongtype field1 val1}
        assert_error "WRONGTYPE Operation against a key*" {r hlen wrongtype}
        assert_error "WRONGTYPE Operation against a key*" {r hscan wrongtype 0}
    }

    test {HMGET - small hash} {
        set keys {}
        set vals {}
        foreach {k v} [array get smallhash] {
            lappend keys $k
            lappend vals $v
        }
        set err {}
        set result [r hmget smallhash {*}$keys]
        if {$vals ne $result} {
            set err "$vals != $result"
            break
        }
        set _ $err
    } {}

    test {HMGET - big hash} {
        set keys {}
        set vals {}
        foreach {k v} [array get bighash] {
            lappend keys $k
            lappend vals $v
        }
        set err {}
        set result [r hmget bighash {*}$keys]
        if {$vals ne $result} {
            set err "$vals != $result"
            break
        }
        set _ $err
    } {}

    set original_max [lindex [r config get hash-max-listpack-entries] 1]
    r config set hash-max-listpack-entries 0
    test {HMGET uses hashtable batch lookup} {
        r del hmgetbatchtest
        for {set i 1} {$i <= 128} {incr i} {
            r hset hmgetbatchtest [format "f%02d" $i] [format "v%02d" $i]
        }

        assert_encoding hashtable hmgetbatchtest
        assert_equal {v01} [r hmget hmgetbatchtest f01]
        assert_equal {v01 {} v01 v04} [r hmget hmgetbatchtest f01 missing f01 f04]

        set fields {missing}
        set expected [list {}]
        for {set i 1} {$i <= 19} {incr i} {
            lappend fields [format "f%02d" $i]
            lappend expected [format "v%02d" $i]
        }
        assert_equal $expected [r hmget hmgetbatchtest {*}$fields]
    }
    r config set hash-max-listpack-entries $original_max

    test {HKEYS - small hash} {
        lsort [r hkeys smallhash]
    } [lsort [array names smallhash *]]

    test {HKEYS - big hash} {
        lsort [r hkeys bighash]
    } [lsort [array names bighash *]]

    test {HVALS - small hash} {
        set vals {}
        foreach {k v} [array get smallhash] {
            lappend vals $v
        }
        set _ [lsort $vals]
    } [lsort [r hvals smallhash]]

    test {HVALS - big hash} {
        set vals {}
        foreach {k v} [array get bighash] {
            lappend vals $v
        }
        set _ [lsort $vals]
    } [lsort [r hvals bighash]]

    test {HGETALL - small hash} {
        lsort [r hgetall smallhash]
    } [lsort [array get smallhash]]

    test {HGETALL - big hash} {
        lsort [r hgetall bighash]
    } [lsort [array get bighash]]

    test {HGETALL against non-existing key} {
        r del htest
        r hgetall htest
    } {}

    test {HGETDEL - single field} {
        r del myhash
        r hset myhash field1 value1
        set rv {}
        lappend rv [r hgetdel myhash FIELDS 1 field1]
        lappend rv [r hexists myhash field1]
        lappend rv [r exists myhash]
        set _ $rv
    } {value1 0 0}

    test {HGETDEL - multiple fields} {
        r del myhash
        r hmset myhash field1 value1 field2 value2 field3 value3
        set rv {}
        lappend rv [r hgetdel myhash FIELDS 2 field1 field3]
        lappend rv [r hexists myhash field1]
        lappend rv [r hexists myhash field2]
        lappend rv [r hexists myhash field3]
        lappend rv [r hget myhash field2]
        set _ $rv
    } {{value1 value3} 0 1 0 value2}

    test {HGETDEL - non-existing field} {
        r del myhash
        r hset myhash field1 value1
        set rv {}
        lappend rv [r hgetdel myhash FIELDS 1 nonexisting]
        lappend rv [r hexists myhash field1]
        set _ $rv
    } {{{}} 1}

    test {HGETDEL - non-existing key and hash after the key is deleted } {
        r del myhash
        r hset myhash field1 value1
        assert_equal {value1 {}} [r hgetdel myhash FIELDS 2 field1 field2]
    }

    test {HGETDEL - non-existing key} {
        r del myhash
        assert_equal {{}} [r hgetdel myhash FIELDS 1 field1]
    }

    test {HGETDEL - mix of existing and non-existing fields} {
        r del myhash
        r hmset myhash a 1 b 2 c 3
        set rv {}
        lappend rv [r hgetdel myhash FIELDS 3 a nonexist b]
        lappend rv [r hexists myhash a]
        lappend rv [r hexists myhash b]
        lappend rv [r hexists myhash c]
        set _ $rv
    } {{1 {} 2} 0 0 1}

    test {HGETDEL - hash becomes empty after deletion} {
        r del myhash
        r hmset myhash a 1 b 2
        set rv {}
        lappend rv [r hgetdel myhash FIELDS 2 a b]
        lappend rv [r exists myhash]
        set _ $rv
    } {{1 2} 0}

    test {HGETDEL - wrong type} {
        r del wrongtype
        r set wrongtype somevalue
        assert_error "*WRONGTYPE*" {r hgetdel wrongtype FIELDS 1 field1}
    }

    test {HGETDEL - wrong number of arguments} {
        assert_error "*wrong number of arguments*" {r hgetdel myhash}
    }

    test {HGETDEL - check for syntax and type errors} {
        assert_error "*ERR syntax error" {r hgetdel myhash a 1 c}
        assert_error "*value is not an integer or out of range" {r hgetdel myhash FIELDS a b c}
        assert_error "*numfields should be greater than 0 and match the provided number of fields" {r hgetdel myhash FIELDS 2 a b c}
        assert_error "*numfields should be greater than 0 and match the provided number of fields" {r hgetdel myhash FIELDS 4 a b c}
    }

    test {HDEL and return value} {
        set rv {}
        lappend rv [r hdel smallhash nokey]
        lappend rv [r hdel bighash nokey]
        set k [lindex [array names smallhash *] 0]
        lappend rv [r hdel smallhash $k]
        lappend rv [r hdel smallhash $k]
        lappend rv [r hget smallhash $k]
        unset smallhash($k)
        set k [lindex [array names bighash *] 0]
        lappend rv [r hdel bighash $k]
        lappend rv [r hdel bighash $k]
        lappend rv [r hget bighash $k]
        unset bighash($k)
        set _ $rv
    } {0 0 1 0 {} 1 0 {}}

    test {HDEL - more than a single value} {
        set rv {}
        r del myhash
        r hmset myhash a 1 b 2 c 3
        assert_equal 0 [r hdel myhash x y]
        assert_equal 2 [r hdel myhash a c f]
        r hgetall myhash
    } {b 2}

    test {HDEL - hash becomes empty before deleting all specified fields} {
        r del myhash
        r hmset myhash a 1 b 2 c 3
        assert_equal 3 [r hdel myhash a b c d e]
        assert_equal 0 [r exists myhash]
    }

    test {HEXISTS} {
        set rv {}
        set k [lindex [array names smallhash *] 0]
        lappend rv [r hexists smallhash $k]
        lappend rv [r hexists smallhash nokey]
        set k [lindex [array names bighash *] 0]
        lappend rv [r hexists bighash $k]
        lappend rv [r hexists bighash nokey]
    } {1 0 1 0}

    test {Is a ziplist encoded Hash promoted on big payload?} {
        r config set hash-max-listpack-value 64
        r hset smallhash foo [string repeat a 1024]
        r debug object smallhash
    } {*hashtable*} {needs:debug}

    test {HINCRBY against nonexistent database key} {
        r del htest
        list [r hincrby htest foo 2]
    } {2}

    test {HINCRBY HINCRBYFLOAT against non-integer increment value} {
        r del incrhash
        r hset incrhash field 5
        assert_error "*value is not an integer*" {r hincrby incrhash field v}
        assert_error "*value is not a*" {r hincrbyfloat incrhash field v}
    }

    test {HINCRBY against nonexistent hash key} {
        set rv {}
        r hdel smallhash tmp
        r hdel bighash tmp
        lappend rv [r hincrby smallhash tmp 2]
        lappend rv [r hget smallhash tmp]
        lappend rv [r hincrby bighash tmp 2]
        lappend rv [r hget bighash tmp]
    } {2 2 2 2}

    test {HINCRBY against hash key created by hincrby itself} {
        set rv {}
        lappend rv [r hincrby smallhash tmp 3]
        lappend rv [r hget smallhash tmp]
        lappend rv [r hincrby bighash tmp 3]
        lappend rv [r hget bighash tmp]
    } {5 5 5 5}

    test {HINCRBY against hash key originally set with HSET} {
        r hset smallhash tmp 100
        r hset bighash tmp 100
        list [r hincrby smallhash tmp 2] [r hincrby bighash tmp 2]
    } {102 102}

    test {HINCRBY over 32bit value} {
        r hset smallhash tmp 17179869184
        r hset bighash tmp 17179869184
        list [r hincrby smallhash tmp 1] [r hincrby bighash tmp 1]
    } {17179869185 17179869185}

    test {HINCRBY over 32bit value with over 32bit increment} {
        r hset smallhash tmp 17179869184
        r hset bighash tmp 17179869184
        list [r hincrby smallhash tmp 17179869184] [r hincrby bighash tmp 17179869184]
    } {34359738368 34359738368}

    test {HINCRBY fails against hash value with spaces (left)} {
        r hset smallhash str " 11"
        r hset bighash str " 11"
        catch {r hincrby smallhash str 1} smallerr
        catch {r hincrby bighash str 1} bigerr
        set rv {}
        lappend rv [string match "ERR *not an integer*" $smallerr]
        lappend rv [string match "ERR *not an integer*" $bigerr]
    } {1 1}

    test {HINCRBY fails against hash value with spaces (right)} {
        r hset smallhash str "11 "
        r hset bighash str "11 "
        catch {r hincrby smallhash str 1} smallerr
        catch {r hincrby bighash str 1} bigerr
        set rv {}
        lappend rv [string match "ERR *not an integer*" $smallerr]
        lappend rv [string match "ERR *not an integer*" $bigerr]
    } {1 1}

    test {HINCRBY can detect overflows} {
        set e {}
        r hset hash n -9223372036854775484
        assert {[r hincrby hash n -1] == -9223372036854775485}
        catch {r hincrby hash n -10000} e
        set e
    } {*overflow*}

    test {HINCRBYFLOAT against nonexistent database key} {
        r del htest
        list [r hincrbyfloat htest foo 2.5]
    } {2.5}

    test {HINCRBYFLOAT against nonexistent hash key} {
        set rv {}
        r hdel smallhash tmp
        r hdel bighash tmp
        lappend rv [roundFloat [r hincrbyfloat smallhash tmp 2.5]]
        lappend rv [roundFloat [r hget smallhash tmp]]
        lappend rv [roundFloat [r hincrbyfloat bighash tmp 2.5]]
        lappend rv [roundFloat [r hget bighash tmp]]
    } {2.5 2.5 2.5 2.5}

    test {HINCRBYFLOAT against hash key created by hincrby itself} {
        set rv {}
        lappend rv [roundFloat [r hincrbyfloat smallhash tmp 3.5]]
        lappend rv [roundFloat [r hget smallhash tmp]]
        lappend rv [roundFloat [r hincrbyfloat bighash tmp 3.5]]
        lappend rv [roundFloat [r hget bighash tmp]]
    } {6 6 6 6}

    test {HINCRBYFLOAT against hash key originally set with HSET} {
        r hset smallhash tmp 100
        r hset bighash tmp 100
        list [roundFloat [r hincrbyfloat smallhash tmp 2.5]] \
             [roundFloat [r hincrbyfloat bighash tmp 2.5]]
    } {102.5 102.5}

    test {HINCRBYFLOAT over 32bit value} {
        r hset smallhash tmp 17179869184
        r hset bighash tmp 17179869184
        list [r hincrbyfloat smallhash tmp 1] \
             [r hincrbyfloat bighash tmp 1]
    } {17179869185 17179869185}

    test {HINCRBYFLOAT over 32bit value with over 32bit increment} {
        r hset smallhash tmp 17179869184
        r hset bighash tmp 17179869184
        list [r hincrbyfloat smallhash tmp 17179869184] \
             [r hincrbyfloat bighash tmp 17179869184]
    } {34359738368 34359738368}

    test {HINCRBYFLOAT fails against hash value with spaces (left)} {
        r hset smallhash str " 11"
        r hset bighash str " 11"
        catch {r hincrbyfloat smallhash str 1} smallerr
        catch {r hincrbyfloat bighash str 1} bigerr
        set rv {}
        lappend rv [string match "ERR *not*float*" $smallerr]
        lappend rv [string match "ERR *not*float*" $bigerr]
    } {1 1}

    test {HINCRBYFLOAT fails against hash value with spaces (right)} {
        r hset smallhash str "11 "
        r hset bighash str "11 "
        catch {r hincrbyfloat smallhash str 1} smallerr
        catch {r hincrbyfloat bighash str 1} bigerr
        set rv {}
        lappend rv [string match "ERR *not*float*" $smallerr]
        lappend rv [string match "ERR *not*float*" $bigerr]
    } {1 1}

    test {HINCRBYFLOAT fails against hash value that contains a null-terminator in the middle} {
        r hset h f "1\x002"
        catch {r hincrbyfloat h f 1} err
        set rv {}
        lappend rv [string match "ERR *not*float*" $err]
    } {1}

    test {HSTRLEN against the small hash} {
        set err {}
        foreach k [array names smallhash *] {
            if {[string length $smallhash($k)] ne [r hstrlen smallhash $k]} {
                set err "[string length $smallhash($k)] != [r hstrlen smallhash $k]"
                break
            }
        }
        set _ $err
    } {}

    test {HSTRLEN against the big hash} {
        set err {}
        foreach k [array names bighash *] {
            if {[string length $bighash($k)] ne [r hstrlen bighash $k]} {
                set err "[string length $bighash($k)] != [r hstrlen bighash $k]"
                puts "HSTRLEN and logical length mismatch:"
                puts "key: $k"
                puts "Logical content: $bighash($k)"
                puts "Server  content: [r hget bighash $k]"
            }
        }
        set _ $err
    } {}

    test {HSTRLEN against nonexistent field} {
        set rv {}
        lappend rv [r hstrlen smallhash __123123123__]
        lappend rv [r hstrlen bighash __123123123__]
        set _ $rv
    } {0 0}

    test {HSTRLEN corner cases} {
        set vals {
            -9223372036854775808 9223372036854775807 9223372036854775808
            {} 0 -1 x
        }
        foreach v $vals {
            r hmset smallhash field $v
            r hmset bighash field $v
            set len1 [string length $v]
            set len2 [r hstrlen smallhash field]
            set len3 [r hstrlen bighash field]
            assert {$len1 == $len2}
            assert {$len2 == $len3}
        }
    }

    test {HINCRBYFLOAT over hash-max-listpack-value encoded with a listpack} {
        set original_max_value [lindex [r config get hash-max-ziplist-value] 1]
        r config set hash-max-listpack-value 8
        
        # hash's value exceeds hash-max-listpack-value
        r del smallhash
        r del bighash
        r hset smallhash tmp 0
        r hset bighash tmp 0
        r hincrbyfloat smallhash tmp 0.000005
        r hincrbyfloat bighash tmp 0.0000005
        assert_encoding listpack smallhash
        assert_encoding hashtable bighash

        # hash's field exceeds hash-max-listpack-value
        r del smallhash
        r del bighash
        r hincrbyfloat smallhash abcdefgh 1
        r hincrbyfloat bighash abcdefghi 1
        assert_encoding listpack smallhash
        assert_encoding hashtable bighash

        r config set hash-max-listpack-value $original_max_value
    }

    test {Hash ziplist regression test for large keys} {
        r hset hash kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk a
        r hset hash kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk b
        r hget hash kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk
    } {b}

    foreach size {10 512} {
        test "Hash fuzzing #1 - $size fields" {
            for {set times 0} {$times < 10} {incr times} {
                catch {unset hash}
                array set hash {}
                r del hash

                # Create
                for {set j 0} {$j < $size} {incr j} {
                    set field [randomValue]
                    set value [randomValue]
                    r hset hash $field $value
                    set hash($field) $value
                }

                # Verify
                foreach {k v} [array get hash] {
                    assert_equal $v [r hget hash $k]
                }
                assert_equal [array size hash] [r hlen hash]
            }
        }

        test "Hash fuzzing #2 - $size fields" {
            for {set times 0} {$times < 10} {incr times} {
                catch {unset hash}
                array set hash {}
                r del hash

                # Create
                for {set j 0} {$j < $size} {incr j} {
                    randpath {
                        set field [randomValue]
                        set value [randomValue]
                        r hset hash $field $value
                        set hash($field) $value
                    } {
                        set field [randomSignedInt 512]
                        set value [randomSignedInt 512]
                        r hset hash $field $value
                        set hash($field) $value
                    } {
                        randpath {
                            set field [randomValue]
                        } {
                            set field [randomSignedInt 512]
                        }
                        r hdel hash $field
                        unset -nocomplain hash($field)
                    }
                }

                # Verify
                foreach {k v} [array get hash] {
                    assert_equal $v [r hget hash $k]
                }
                assert_equal [array size hash] [r hlen hash]
            }
        }
    }

    test {Stress test the hash ziplist -> hashtable encoding conversion} {
        r config set hash-max-ziplist-entries 32
        for {set j 0} {$j < 100} {incr j} {
            r del myhash
            for {set i 0} {$i < 64} {incr i} {
                r hset myhash [randomValue] [randomValue]
            }
            assert_encoding hashtable myhash
        }
    }

    # The following test can only be executed if we don't use Valgrind, and if
    # we are using x86_64 architecture, because:
    #
    # 1) Valgrind has floating point limitations, no support for 80 bits math.
    # 2) Other archs may have the same limits.
    #
    # 1.23 cannot be represented correctly with 64 bit doubles, so we skip
    # the test, since we are only testing pretty printing here and is not
    # a bug if the program outputs things like 1.299999...
    if {[string match *x86_64* [exec uname -a]]} {
        test {Test HINCRBYFLOAT for correct float representation (issue #2846)} {
            r del myhash
            assert {[r hincrbyfloat myhash float 1.23] eq {1.23}}
            assert {[r hincrbyfloat myhash float 0.77] eq {2}}
            assert {[r hincrbyfloat myhash float -0.1] eq {1.9}}
        } {} {valgrind:skip}
    }

    test {Hash ziplist of various encodings} {
        r del k
        config_set hash-max-ziplist-entries 1000000000
        config_set hash-max-ziplist-value 1000000000
        r hset k ZIP_INT_8B 127
        r hset k ZIP_INT_16B 32767
        r hset k ZIP_INT_32B 2147483647
        r hset k ZIP_INT_64B 9223372036854775808
        r hset k ZIP_INT_IMM_MIN 0
        r hset k ZIP_INT_IMM_MAX 12
        r hset k ZIP_STR_06B [string repeat x 31]
        r hset k ZIP_STR_14B [string repeat x 8191]
        r hset k ZIP_STR_32B [string repeat x 65535]
        set k [r hgetall k]
        set dump [r dump k]

        # will be converted to dict at RESTORE
        config_set hash-max-ziplist-entries 2
        config_set sanitize-dump-payload no mayfail
        r restore kk 0 $dump
        set kk [r hgetall kk]

        # make sure the values are right
        assert_equal [lsort $k] [lsort $kk]
        assert_equal [dict get $k ZIP_STR_06B] [string repeat x 31]
        set k [dict remove $k ZIP_STR_06B]
        assert_equal [dict get $k ZIP_STR_14B] [string repeat x 8191]
        set k [dict remove $k ZIP_STR_14B]
        assert_equal [dict get $k ZIP_STR_32B] [string repeat x 65535]
        set k [dict remove $k ZIP_STR_32B]
        set _ $k
    } {ZIP_INT_8B 127 ZIP_INT_16B 32767 ZIP_INT_32B 2147483647 ZIP_INT_64B 9223372036854775808 ZIP_INT_IMM_MIN 0 ZIP_INT_IMM_MAX 12}

    test {Hash ziplist of various encodings - sanitize dump} {
        config_set sanitize-dump-payload yes mayfail
        r restore kk 0 $dump replace
        set k [r hgetall k]
        set kk [r hgetall kk]

        # make sure the values are right
        assert_equal [lsort $k] [lsort $kk]
        assert_equal [dict get $k ZIP_STR_06B] [string repeat x 31]
        set k [dict remove $k ZIP_STR_06B]
        assert_equal [dict get $k ZIP_STR_14B] [string repeat x 8191]
        set k [dict remove $k ZIP_STR_14B]
        assert_equal [dict get $k ZIP_STR_32B] [string repeat x 65535]
        set k [dict remove $k ZIP_STR_32B]
        set _ $k
    } {ZIP_INT_8B 127 ZIP_INT_16B 32767 ZIP_INT_32B 2147483647 ZIP_INT_64B 9223372036854775808 ZIP_INT_IMM_MIN 0 ZIP_INT_IMM_MAX 12}

    # On some platforms strtold("+inf") with valgrind returns a non-inf result
    test {HINCRBYFLOAT does not allow NaN or Infinity} {
        assert_error "*value is NaN or Infinity*" {r hincrbyfloat hfoo field +inf}
        assert_equal 0 [r exists hfoo]
    } {} {valgrind:skip}

    test {HINCRBYFLOAT rejects a NaN increment} {
        r del hfoo
        assert_error "*value is not a valid float*" {r hincrbyfloat hfoo field nan}
    }

    test {HINCRBYFLOAT with an infinite field value} {
        r del hfoo
        r hset hfoo field inf
        assert_error "*increment would produce NaN or Infinity*" {r hincrbyfloat hfoo field 1}
        assert_equal inf [r hget hfoo field]
        # An infinite increment is dropped before the result is ever computed.
        assert_error "*value is NaN or Infinity*" {r hincrbyfloat hfoo field -inf}
        assert_equal inf [r hget hfoo field]
    } {} {valgrind:skip}

    # The following tests target the exact-length reply header fast path of
    # HGETALL/HKEYS/HVALS: when a hash has no volatile (TTL-bearing) fields the
    # aggregate header is emitted up front instead of via a deferred node.
    foreach proto {2 3} {
        foreach enc {listpack hashtable} {
            test "HGETALL/HKEYS/HVALS exact-length header - $enc - RESP$proto" {
                set original_max_entries [lindex [r config get hash-max-listpack-entries] 1]
                set original_max_value [lindex [r config get hash-max-listpack-value] 1]
                with_cleanup {
                    r hello $proto
                    if {$enc eq "hashtable"} {
                        r config set hash-max-listpack-entries 16
                    } else {
                        r config set hash-max-listpack-entries 128
                        r config set hash-max-listpack-value 64
                    }
                    r del myhash
                    unset -nocomplain expect
                    array set expect {}
                    for {set i 0} {$i < 100} {incr i} {
                        r hset myhash field:$i value:$i
                        set expect(field:$i) value:$i
                    }
                    assert_encoding $enc myhash
                    set res [r hgetall myhash]
                    assert_equal 100 [expr {[llength $res] / 2}]
                    foreach {k v} $res {
                        assert_equal $expect($k) $v
                    }
                    assert_equal [lsort [array names expect]] [lsort [r hkeys myhash]]
                    assert_equal 100 [llength [r hvals myhash]]
                } {
                    r config set hash-max-listpack-entries $original_max_entries
                    r config set hash-max-listpack-value $original_max_value
                    r hello 2
                }
            }
        }
    }

    test {HGETALL fused bulk reply boundaries} {
        with_config hash-max-listpack-entries 0 {
            r del myhash
            foreach len {0 9 10 31 32 511 512 513} {
                r hset myhash len:$len [string repeat x $len]
            }
            assert_encoding hashtable myhash
            set res [dict create {*}[r hgetall myhash]]
            foreach len {0 9 10 31 32 511 512 513} {
                assert_equal [string repeat x $len] [dict get $res len:$len]
            }
        }
    }

    test {HGETALL fused bulk reply crosses the static reply buffer boundary} {
        # Every field and value uses the fused path. With fixed-size elements,
        # one value straddles the end of the 16 KB static buffer and spills into
        # the reply list.
        with_config hash-max-listpack-entries 0 {
            r del myhash
            set value [string repeat x 128]
            for {set i 0} {$i < 128} {incr i} {
                r hset myhash [format "field:%03d" $i] $value
            }
            assert_encoding hashtable myhash
            set res [r hgetall myhash]
            assert_equal 128 [expr {[llength $res] / 2}]
            foreach {k v} $res {
                assert_equal 9 [string length $k]
                assert_equal $value $v
            }
        }
    }

    test {HGETALL/HKEYS/HVALS on a hash with volatile fields (deferred header path)} {
        set original_max_entries [lindex [r config get hash-max-listpack-entries] 1]
        with_cleanup {
            r config set hash-max-listpack-entries 16
            r del myhash
            for {set i 0} {$i < 100} {incr i} {
                r hset myhash field:$i value:$i
            }
            assert_encoding hashtable myhash
            # A TTL far in the future: the fields stay alive, but their presence
            # forces the deferred-length slow path.
            assert_equal {1} [r hexpire myhash 1000 FIELDS 1 field:0]
            set res [r hgetall myhash]
            assert_equal 100 [expr {[llength $res] / 2}]
            foreach {k v} $res {
                assert_equal "value:[string range $k 6 end]" $v
            }
            assert_equal 100 [llength [r hkeys myhash]]
            assert_equal 100 [llength [r hvals myhash]]
        } {
            r config set hash-max-listpack-entries $original_max_entries
        }
    }

    foreach enc {listpack hashtable} {
        test "HGETALL exact-length path after the last field TTL is removed - $enc" {
            set original_max_entries [lindex [r config get hash-max-listpack-entries] 1]
            set original_max_value [lindex [r config get hash-max-listpack-value] 1]
            with_cleanup {
                if {$enc eq "hashtable"} {
                    r config set hash-max-listpack-entries 0
                } else {
                    r config set hash-max-listpack-entries 128
                    r config set hash-max-listpack-value 64
                }
                r del myhash
                r hset myhash field:0 value:0 field:1 value:1
                assert_encoding $enc myhash
                assert_equal {1} [r hexpire myhash 1000 FIELDS 1 field:0]
                assert_equal {1} [r hpersist myhash FIELDS 1 field:0]
                set res [dict create {*}[r hgetall myhash]]
                assert_equal value:0 [dict get $res field:0]
                assert_equal value:1 [dict get $res field:1]
                assert_equal {field:0 field:1} [lsort [r hkeys myhash]]
                assert_equal {value:0 value:1} [lsort [r hvals myhash]]
            } {
                r config set hash-max-listpack-entries $original_max_entries
                r config set hash-max-listpack-value $original_max_value
            }
        }
    }
}

start_server {config "minimal.conf" tags {"hash" "external:skip"} overrides {io-threads 4 io-threads-always-active yes hash-max-listpack-entries 0}} {
    test "HGETALL correctness with io-threads" {
        r del hgetallhash
        set value [string repeat x 128]
        for {set i 0} {$i < 100} {incr i} {
            r hset hgetallhash field:$i $value
        }
        assert_encoding hashtable hgetallhash

        set rd [valkey_deferring_client]
        with_cleanup {
            $rd hgetall hgetallhash
            $rd flush
            set res [dict create {*}[$rd read]]
            assert_equal 100 [dict size $res]
            foreach v [dict values $res] {
                assert_equal $value $v
            }
        } {
            $rd close
        }
    }

    test "Hash nested prefetch - HGET correctness with pipelined commands" {
        for {set i 0} {$i < 200} {incr i} {
            r hset myhash "field:$i" "value:$i"
        }
        assert_encoding hashtable myhash

        set rd [valkey_deferring_client]
        for {set i 0} {$i < 50} {incr i} {
            $rd hget myhash "field:$i"
        }
        $rd flush
        for {set i 0} {$i < 50} {incr i} {
            assert_equal "value:$i" [$rd read]
        }
        $rd close
    }

    test "Hash nested prefetch - HMGET multi-field correctness" {
        set rd [valkey_deferring_client]
        $rd hmget myhash field:0 field:1 field:2 field:3 field:4
        $rd flush
        set result [$rd read]
        assert_equal [list value:0 value:1 value:2 value:3 value:4] $result
        $rd close
    }

    test "Hash nested prefetch - HDEL correctness with pipelined commands" {
        set rd [valkey_deferring_client]
        $rd hget myhash field:10
        $rd hdel myhash field:199
        $rd hget myhash field:199
        $rd flush
        assert_equal "value:10" [$rd read]
        assert_equal 1 [$rd read]
        assert_equal {} [$rd read]
        $rd close
    }

    test "Hash nested prefetch - correctness with a forced multi-key batch" {
        set server_pid [s process_id]

        # Suspend the server while the commands are sent so they are all read
        # together, which is the case where the prefetch batch holds several keys
        # and the nested walk is interleaved across them.
        set clients {}
        for {set c 0} {$c < 16} {incr c} {
            lappend clients [valkey_deferring_client]
        }
        pause_process $server_pid
        set idx 0
        foreach rd $clients {
            $rd hget myhash "field:$idx"
            $rd flush
            incr idx
        }
        resume_process $server_pid

        set idx 0
        foreach rd $clients {
            assert_equal "value:$idx" [$rd read]
            incr idx
        }
        foreach rd $clients { $rd close }
    }

    test "Hash nested prefetch - large non-embedded values exercise value phase" {
        set big [string repeat "x" 512]
        for {set i 0} {$i < 200} {incr i} {
            r hset bighash "field:$i" "$big:$i"
        }
        assert_encoding hashtable bighash

        set clients {}
        for {set c 0} {$c < 8} {incr c} {
            set rd [valkey_deferring_client]
            lappend clients $rd
            for {set i 0} {$i < 100} {incr i} {
                $rd hget bighash "field:[expr {$i % 200}]"
            }
            $rd flush
        }
        foreach rd $clients {
            for {set i 0} {$i < 100} {incr i} {
                assert_equal "$big:$i" [$rd read]
            }
            $rd close
        }
    }
}
