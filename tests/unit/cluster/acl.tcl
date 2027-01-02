# Test ACL permissions for cluster commands

tags {tls:skip external:skip cluster} {
    start_cluster 1 0 {tags {acl} overrides {cluster-databases 1}} {
        test {CLUSTER slot key commands respect resetdbs in a single database cluster} {
            R 0 ACL SETUSER cluster-monitor on nopass resetdbs -@all +cluster
            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-monitor ""
            set slot [$r2 cluster keyslot FC]
            assert_error "*NOPERM*database*" {$r2 cluster countkeysinslot $slot}
            assert_error "*NOPERM*database*" {$r2 cluster getkeysinslot $slot 10}
            $r2 close
            R 0 ACL DELUSER cluster-monitor
        }
    }

    start_cluster 2 0 {tags {"external:skip cluster acl"}} {
        test {Test CLUSTER slot key commands with database permissions} {
            set slot [R 0 CLUSTER KEYSLOT "{FC}private"]
            R 0 SET "{FC}private" secret
            R 0 SELECT 1
            R 0 SET "{FC}allowed" value
            R 0 SELECT 0

            R 0 ACL SETUSER cluster-slot-user on nopass +cluster +select ~* db=1
            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-slot-user ""

            # DB 0, which is forbidden.
            assert_error "*NOPERM*database*" {$r2 cluster countkeysinslot $slot}
            assert_error "*NOPERM*database*" {$r2 cluster getkeysinslot $slot 10}

            # DB 1, which is allowed.
            $r2 select 1
            assert_equal 1 [$r2 cluster countkeysinslot $slot]
            assert_equal [list "{FC}allowed"] [$r2 cluster getkeysinslot $slot 10]

            $r2 close
            R 0 ACL DELUSER cluster-slot-user
            R 0 DEL "{FC}private"
            R 0 SELECT 1
            R 0 DEL "{FC}allowed"
            R 0 SELECT 0
        }

        test {Test CLUSTER MIGRATESLOTS with database permissions} {
            set target_id [R 1 CLUSTER MYID]
            
            R 0 ACL SETUSER cluster-migrate-user on nopass +cluster +select ~* db=0
            
            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-migrate-user ""
            $r2 select 0
            
            catch {$r2 cluster migrateslots slotsrange 100 100 node $target_id} e
            assert_match "*NOPERM*database*" $e
            
            R 0 ACL SETUSER cluster-migrate-user alldbs
            
            catch {$r2 cluster migrateslots slotsrange 100 100 node $target_id} e
            assert {![string match "*NOPERM*database*" $e]}
            
            $r2 close
            R 0 ACL DELUSER cluster-migrate-user
        }

        test {Test CLUSTER CANCELSLOTMIGRATIONS with database permissions} {
            R 0 ACL SETUSER cluster-cancel-user on nopass +cluster +select ~* db=0
            
            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-cancel-user ""
            $r2 select 0
            
            catch {$r2 cluster cancelslotmigrations} e
            assert_match "*NOPERM*database*" $e
            
            R 0 ACL SETUSER cluster-cancel-user alldbs
            
            catch {$r2 cluster cancelslotmigrations} e
            assert {![string match "*NOPERM*database*" $e]}
            
            $r2 close
            R 0 ACL DELUSER cluster-cancel-user
        }

        test {Test CLUSTER FLUSHSLOT with database permissions} {
            R 0 ACL SETUSER cluster-flushslot-user on nopass +cluster +select ~* db=0

            set r2 [valkey [srv 0 host] [srv 0 port] 0 $::tls]
            $r2 auth cluster-flushslot-user ""
            $r2 select 0

            set key_slot [R 0 CLUSTER KEYSLOT FC]

            assert_error "*NOPERM*database*" {$r2 cluster flushslot $key_slot}
            assert_error "*NOPERM*database*" {$r2 cluster flushslot $key_slot SYNC}
            assert_error "*NOPERM*database*" {$r2 cluster flushslot $key_slot ASYNC}

            R 0 ACL SETUSER cluster-flushslot-user alldbs

            assert_equal {OK} [$r2 cluster flushslot $key_slot]

            $r2 close
            R 0 ACL DELUSER cluster-flushslot-user
        }
    }
}
