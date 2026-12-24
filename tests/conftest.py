import pytest

import lab


@pytest.fixture
def stack(tmp_path_factory):
    made = []

    def make(*a, **kw):
        s = lab.Stack(tmp_path_factory.mktemp("s"), *a, **kw)
        made.append(s)
        return s
    yield make
    errs = []
    for s in made:
        try:
            s.stop()
        except AssertionError as e:
            errs.append(str(e))
    assert not errs, "\n".join(errs)


def pytest_report_header(config):
    return f"haproxy: {lab.HAPROXY}"
