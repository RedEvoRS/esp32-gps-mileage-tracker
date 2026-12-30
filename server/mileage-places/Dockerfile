FROM python:3.12-slim

RUN useradd --create-home --shell /bin/bash app

WORKDIR /app

COPY mileage-places/requirements.txt /app/
RUN pip install --no-cache-dir --require-hashes -r requirements.txt

# DuckDB's HTTPS reader is a signed add-on. It goes into the image here, so the
# running service never downloads one (places.py turns that off as well).
ENV DUCKDB_EXTENSIONS=/opt/duckdb
RUN python -c "import duckdb; duckdb.connect(config={'extension_directory': '/opt/duckdb'}).execute('INSTALL httpfs')"

COPY mileage-places/places.py /app/
COPY common/ /app/common/
ENV PYTHONPATH=/app
ENV PYTHONUNBUFFERED=1

# /cache holds downloaded map squares. They can be deleted at any time.
RUN mkdir -p /cache && chown -R app:app /cache /app

ARG SERVER_VERSION=unversioned
ENV SERVER_VERSION=${SERVER_VERSION}

USER app

CMD ["python", "places.py"]
