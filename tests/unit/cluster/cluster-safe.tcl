start_cluster 3 0 {tags {external:skip cluster shutdown}} {
    test "Test shutdown safe is working" {
        assert_error {ERR Errors trying to SHUTDOWN*} {R 0 shutdown safe}
        assert_error {ERR Errors trying to SHUTDOWN*} {R 1 shutdown safe}
        assert_error {ERR Errors trying to SHUTDOWN*} {R 2 shutdown safe}

        catch {R 0 shutdown safe force}
        wait_for_condition 1000 50 {
            [CI 1 cluster_state] eq {fail} &&
            [CI 2 cluster_state] eq {fail}
        } else {
            fail "Cluster doesn't fail"
        }
    }
}

start_cluster 3 1 {tags {external:skip cluster}} {
    test "Test cluster reset safe is working" {
        assert_error {ERR Resetting a primary with slots is not safe} {R 0 CLUSTER RESET SAFE}
        assert_error {ERR Resetting a primary with slots is not safe} {R 0 CLUSTER RESET HARD SAFE}
        assert_error {*syntax*} {R 0 CLUSTER RESET HARD SOFT}
        assert_error {*syntax*} {R 0 CLUSTER RESET HARD SAFE FOO}

        # A replica is not a voting primary, so SAFE allows resetting it.
        assert_equal {OK} [R 3 CLUSTER RESET SAFE]

        # Without SAFE, resetting a voting primary makes the cluster fail.
        assert_equal {OK} [R 0 CLUSTER RESET]
        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {fail}
        } else {
            fail "Cluster doesn't fail"
        }
    }
}

start_cluster 3 1 {tags {external:skip cluster}} {
    test "Test cluster forget safe is working" {
        set R1_nodeid [R 1 CLUSTER MYID]
        assert_error {ERR Forgetting a primary with slots is not safe} {R 0 CLUSTER FORGET $R1_nodeid SAFE}
        assert_error {*syntax*} {R 0 CLUSTER FORGET $R1_nodeid FOO}

        # A replica is not a voting primary, so SAFE allows forgetting it.
        set R3_nodeid [R 3 CLUSTER MYID]
        assert_equal {OK} [R 0 CLUSTER FORGET $R3_nodeid SAFE]

        # Without SAFE, forgetting a voting primary makes the cluster fail (except for R1).
        assert_equal {OK} [R 0 CLUSTER FORGET $R1_nodeid]
        wait_for_condition 1000 50 {
            [CI 0 cluster_state] eq {fail} &&
            [CI 2 cluster_state] eq {fail} &&
            [CI 3 cluster_state] eq {fail}
        } else {
            fail "Cluster doesn't fail"
        }
    }
}
