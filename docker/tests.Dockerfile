FROM python:3.13-slim
RUN pip install --no-cache-dir aerospike==16.* pytest docker
WORKDIR /tests
